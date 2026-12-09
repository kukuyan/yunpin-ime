// SPDX-License-Identifier: Apache-2.0
package integration_test

import (
	"bytes"
	"context"
	"crypto/ed25519"
	"encoding/base64"
	"encoding/hex"
	"errors"
	"io"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"reflect"
	"sync"
	"testing"

	"github.com/kukuyan/yunpin-ime/localstore"
	"github.com/kukuyan/yunpin-ime/protocol"
	syncserver "github.com/kukuyan/yunpin-ime/sync/server"
	"github.com/kukuyan/yunpin-ime/syncclient"
)

type dropFirstSyncResponse struct {
	base http.RoundTripper
	once sync.Once
}

func (transport *dropFirstSyncResponse) RoundTrip(request *http.Request) (*http.Response, error) {
	response, err := transport.base.RoundTrip(request)
	if err != nil {
		return nil, err
	}
	dropped := false
	if request.URL.Path == "/v1/sync" {
		transport.once.Do(func() { dropped = true })
	}
	if !dropped {
		return response, nil
	}
	_, _ = io.Copy(io.Discard, response.Body)
	_ = response.Body.Close()
	return nil, errors.New("synthetic lost response after relay commit")
}

func syntheticRegistration(seed byte, recovery []byte) (syncclient.AccountRegistration, protocol.DeviceKeys) {
	random := make([]byte, 96)
	for index := range random {
		random[index] = seed + byte(index)
	}
	keys, err := protocol.NewDeviceKeys(bytes.NewReader(random))
	if err != nil {
		panic(err)
	}
	return syncclient.AccountRegistration{
		RecoveryAuthentication: recovery,
		DeviceRegistration: syncclient.DeviceRegistration{
			DeviceNameCiphertext: bytes.Repeat([]byte{seed + 0x10}, 32),
			Ed25519PublicKey:     keys.Ed25519Public,
			X25519PublicKey:      keys.X25519Public,
		},
	}, keys
}

func openSynchronizedStore(t *testing.T, deviceID []byte, dataKey, idKey []byte) *localstore.Store {
	t.Helper()
	store, err := localstore.OpenForDevice(context.Background(), filepath.Join(t.TempDir(), "private.db"), dataKey, idKey, hex.EncodeToString(deviceID))
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { _ = store.Close() })
	return store
}

func TestTwoHeadlessDesktopWorkersConvergeAndRetryLostResponse(t *testing.T) {
	ctx := context.Background()
	application, err := syncserver.New(ctx, filepath.Join(t.TempDir(), "sync.db"), nil)
	if err != nil {
		t.Fatal(err)
	}
	defer application.Close()
	relay := httptest.NewServer(application)
	defer relay.Close()
	endpoint, err := syncclient.ParseEndpoint(relay.URL, syncclient.EndpointPolicy{AllowPrivateHTTP: true})
	if err != nil {
		t.Fatal(err)
	}
	normalClient := integrationAuthenticatedClient(t, ctx, endpoint)
	recoveryKey := bytes.Repeat([]byte{0x30}, 32)
	recoveryAuthenticationWire, err := protocol.RecoveryAuthentication(recoveryKey)
	if err != nil {
		t.Fatal(err)
	}
	recoveryAuthentication, err := base64.RawURLEncoding.DecodeString(recoveryAuthenticationWire)
	if err != nil {
		t.Fatal(err)
	}
	registrationA, keysA := syntheticRegistration(0x41, recoveryAuthentication)
	provisioningRandom := make([]byte, 96)
	for index := range provisioningRandom {
		provisioningRandom[index] = byte(index + 1)
	}
	credentialsA, err := syncclient.GenerateAccountCredentials(bytes.NewReader(provisioningRandom))
	if err != nil {
		t.Fatal(err)
	}
	accountA, err := normalClient.CreateAccount(ctx, credentialsA, registrationA)
	if err != nil {
		t.Fatal(err)
	}
	objectIDKey := bytes.Repeat([]byte{0x52}, 32)
	epochKey := bytes.Repeat([]byte{0x53}, 32)
	recoveryBox, err := protocol.SealRecoveryPackage(recoveryKey, protocol.RecoveryPackage{
		AccountID: accountA.AccountID, CurrentEpoch: 1, EpochKey: epochKey, ObjectIDKey: objectIDKey,
	}, bytes.NewReader(bytes.Repeat([]byte{0x54}, 24)))
	if err != nil {
		t.Fatal(err)
	}
	if err := normalClient.PutKeyring(ctx, accountA.DeviceToken, 1, recoveryBox); err != nil {
		t.Fatal(err)
	}
	if err := normalClient.SealAccount(ctx, accountA.AccountID, accountA.DeviceToken); err != nil {
		t.Fatal(err)
	}
	registrationB, keysB := syntheticRegistration(0x42, recoveryAuthentication)
	deviceRandom := make([]byte, 80)
	for index := range deviceRandom {
		deviceRandom[index] = byte(index + 101)
	}
	credentialsB, err := syncclient.GenerateDeviceCredentials(accountA.AccountID, bytes.NewReader(deviceRandom))
	if err != nil {
		t.Fatal(err)
	}
	invitation, err := syncclient.GeneratePairingInvitation(accountA, registrationA.DeviceRegistration,
		bytes.NewReader(bytes.Repeat([]byte{0x65}, 48)))
	if err != nil {
		t.Fatal(err)
	}
	invitation, err = normalClient.CreatePairing(ctx, accountA, invitation)
	if err != nil {
		t.Fatal(err)
	}
	transcript, err := normalClient.JoinPairing(ctx, invitation, credentialsB, registrationB.DeviceRegistration)
	if err != nil {
		t.Fatal(err)
	}
	roster, err := protocol.SignPairingRoster(accountA.AccountID, 1, []protocol.PairingRosterDevice{
		{DeviceID: accountA.DeviceID, Ed25519PublicKey: keysA.Ed25519Public, X25519PublicKey: keysA.X25519Public},
		{DeviceID: credentialsB.DeviceID, Ed25519PublicKey: keysB.Ed25519Public, X25519PublicKey: keysB.X25519Public},
	}, accountA.DeviceID, keysA.Ed25519Private)
	if err != nil {
		t.Fatal(err)
	}
	pairingPackage := protocol.PairingPackage{
		CurrentEpoch: 1, EpochKeys: []protocol.PairingEpochKey{{Epoch: 1, Key: epochKey}},
		ObjectIDKey: objectIDKey, Roster: roster,
	}
	pairingBox, err := syncclient.SealPairingPackage(invitation, transcript, pairingPackage,
		keysA.X25519Private, bytes.NewReader(bytes.Repeat([]byte{0x66}, 24)))
	if err != nil {
		t.Fatal(err)
	}
	if err := normalClient.ApprovePairing(ctx, invitation.PairingID, accountA.DeviceToken, pairingBox); err != nil {
		t.Fatal(err)
	}
	claim, err := normalClient.ClaimPairing(ctx, invitation, credentialsB, transcript, keysB.Ed25519Private)
	if err != nil {
		t.Fatal(err)
	}
	openedPairing, err := syncclient.OpenPairingClaim(invitation, credentialsB, transcript, keysB.X25519Private, claim)
	if err != nil || !reflect.DeepEqual(openedPairing, pairingPackage) {
		t.Fatalf("authenticated pairing package mismatch: payload=%#v err=%v", openedPairing, err)
	}
	if state, err := normalClient.ReadyPairing(ctx, invitation.PairingID, credentialsB.DeviceToken); err != nil || state != "ready" {
		t.Fatalf("joining device readiness state=%q err=%v", state, err)
	}
	if err := normalClient.FinalizePairing(ctx, invitation.PairingID, accountA.DeviceToken); err != nil {
		t.Fatal(err)
	}
	if state, err := normalClient.ReadyPairing(ctx, invitation.PairingID, credentialsB.DeviceToken); err != nil || state != "finalized" {
		t.Fatalf("finalized joining state=%q err=%v", state, err)
	}
	accountB := claim.Account
	if !bytes.Equal(accountA.AccountID, accountB.AccountID) || bytes.Equal(accountA.DeviceID, accountB.DeviceID) {
		t.Fatal("account recovery did not create a distinct device in the same account")
	}
	keyrings, err := normalClient.GetKeyrings(ctx, accountB.DeviceToken)
	if err != nil || len(keyrings) != 1 || keyrings[0].Epoch != 1 || keyrings[0].WriterDeviceID != hex.EncodeToString(accountA.DeviceID) {
		t.Fatalf("recovered device did not receive the strict keyring: keyrings=%#v err=%v", keyrings, err)
	}
	recovered, err := protocol.OpenRecoveryPackage(recoveryKey, keyrings[0].Box)
	if err != nil || !bytes.Equal(recovered.AccountID, accountA.AccountID) ||
		!bytes.Equal(recovered.ObjectIDKey, objectIDKey) || !bytes.Equal(recovered.EpochKey, epochKey) || recovered.CurrentEpoch != 1 {
		t.Fatalf("recovery keyring did not restore client keys: recovered=%#v err=%v", recovered, err)
	}

	storeA := openSynchronizedStore(t, accountA.DeviceID, bytes.Repeat([]byte{0x51}, 32), objectIDKey)
	storeB := openSynchronizedStore(t, accountB.DeviceID, bytes.Repeat([]byte{0x61}, 32), openedPairing.ObjectIDKey)
	phrase := localstore.Phrase{Text: "合成桌面同步测试", Pinyin: "he cheng zhuo mian tong bu ce shi", Pinned: true}
	if err := storeA.SaveExplicit(ctx, phrase); err != nil {
		t.Fatal(err)
	}
	verificationKeys := map[string]ed25519.PublicKey{
		hex.EncodeToString(accountA.DeviceID): keysA.Ed25519Public,
		hex.EncodeToString(accountB.DeviceID): keysB.Ed25519Public,
	}
	sessionA := syncclient.Session{
		AccountID: accountA.AccountID, DeviceID: accountA.DeviceID, DeviceToken: accountA.DeviceToken,
		KeyEpoch: 1, EpochKeys: map[uint64][]byte{1: epochKey}, SigningPrivate: keysA.Ed25519Private,
		VerificationKeys: verificationKeys,
	}
	sessionB := syncclient.Session{
		AccountID: accountB.AccountID, DeviceID: accountB.DeviceID, DeviceToken: accountB.DeviceToken,
		KeyEpoch: openedPairing.CurrentEpoch, EpochKeys: map[uint64][]byte{openedPairing.CurrentEpoch: openedPairing.EpochKeys[0].Key}, SigningPrivate: keysB.Ed25519Private,
		VerificationKeys: verificationKeys,
	}
	droppingClient := syncclient.New(endpoint, syncclient.WithTransport(&dropFirstSyncResponse{base: http.DefaultTransport}))
	workerA := syncclient.Worker{Client: droppingClient, Store: storeA, Session: sessionA}
	if _, err := workerA.SyncOnce(ctx); err == nil {
		t.Fatal("synthetic lost response did not reach the client")
	}
	stateAfterLoss, err := storeA.LoadSyncState(ctx)
	if err != nil || stateAfterLoss.Prepared == nil || stateAfterLoss.NextDeviceSequence != 1 {
		t.Fatalf("exact retry state was not retained: state=%#v err=%v", stateAfterLoss, err)
	}
	workerA.Client = normalClient
	results, err := workerA.SyncUntilIdle(ctx, 4)
	if err != nil || len(results) == 0 || !results[0].Uploaded {
		t.Fatalf("idempotent upload retry failed: results=%#v err=%v", results, err)
	}
	stateA, err := storeA.LoadSyncState(ctx)
	if err != nil || stateA.Prepared != nil || stateA.NextDeviceSequence != 2 || len(stateA.PreviousHash) != 32 {
		t.Fatalf("device A chain did not advance exactly once: state=%#v err=%v", stateA, err)
	}

	workerB := syncclient.Worker{Client: normalClient, Store: storeB, Session: sessionB}
	if _, err := workerB.SyncUntilIdle(ctx, 4); err != nil {
		t.Fatal(err)
	}
	snapshotB, err := storeB.Snapshot(ctx)
	if err != nil || len(snapshotB.Phrases) != 1 || snapshotB.Phrases[0].Text != phrase.Text || !snapshotB.Phrases[0].Pinned {
		t.Fatalf("device B did not merge device A phrase: snapshot=%#v err=%v", snapshotB, err)
	}
	if _, err := storeB.RecordSelection(ctx, phrase, localstore.LearningContext{}); err != nil {
		t.Fatal(err)
	}
	if _, err := storeB.RecordSelection(ctx, phrase, localstore.LearningContext{}); err != nil {
		t.Fatal(err)
	}
	if _, err := workerB.SyncUntilIdle(ctx, 4); err != nil {
		t.Fatal(err)
	}
	if _, err := workerA.SyncUntilIdle(ctx, 4); err != nil {
		t.Fatal(err)
	}
	snapshotA, err := storeA.Snapshot(ctx)
	if err != nil || len(snapshotA.Phrases) != 1 || snapshotA.Phrases[0].UseCount != 2 {
		t.Fatalf("device A did not merge device B count: snapshot=%#v err=%v", snapshotA, err)
	}

	t.Run("contact add remove and restore preserve the same manual reading", func(t *testing.T) {
		reading := localstore.ContactReading{Text: "甲行丙", Pinyin: "jia hang bing"}
		other := localstore.ContactReading{Text: "甲行丙", Pinyin: "jia xing bing"}
		if err := storeB.SaveExplicit(ctx, localstore.Phrase{Text: reading.Text, Pinyin: reading.Pinyin,
			UseCount: 7, Pinned: true}); err != nil {
			t.Fatal(err)
		}
		if _, err := workerB.SyncUntilIdle(ctx, 8); err != nil {
			t.Fatal(err)
		}
		check := func(wanted []localstore.ContactReading, changes localstore.ContactChanges, expectOther bool) {
			t.Helper()
			got, err := storeA.ReplaceContacts(ctx, wanted)
			if err != nil || got != changes {
				t.Fatalf("contact changes=%+v, want %+v, error=%v", got, changes, err)
			}
			if _, err := workerA.SyncUntilIdle(ctx, 8); err != nil {
				t.Fatal(err)
			}
			if _, err := workerB.SyncUntilIdle(ctx, 8); err != nil {
				t.Fatal(err)
			}
			snapshot, err := storeB.Snapshot(ctx)
			if err != nil {
				t.Fatal(err)
			}
			var manual, firstContact, otherContact bool
			for _, row := range snapshot.Phrases {
				if row.Text != reading.Text {
					continue
				}
				if contact, active := localstore.ActiveContact(row); active {
					if !row.Deleted || row.Pinned || row.UseCount != 0 {
						t.Fatal("legacy clients would expose the contact transport record")
					}
					firstContact = firstContact || contact == reading
					otherContact = otherContact || contact == other
				} else if !row.Deleted {
					manual = row.Pinned && row.UseCount == 7 && row.Pinyin == reading.Pinyin
				}
			}
			if !manual || !firstContact || otherContact != expectOther {
				t.Fatal("encrypted sync did not converge on the separate contact and manual readings")
			}
		}
		check([]localstore.ContactReading{reading, other, reading}, localstore.ContactChanges{Active: 2, Added: 2}, true)
		check([]localstore.ContactReading{reading, other}, localstore.ContactChanges{Active: 2}, true)
		check([]localstore.ContactReading{reading}, localstore.ContactChanges{Active: 1, Removed: 1}, false)
		check([]localstore.ContactReading{reading, other}, localstore.ContactChanges{Active: 2, Added: 1}, true)
	})
}
