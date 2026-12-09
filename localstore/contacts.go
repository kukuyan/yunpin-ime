// SPDX-License-Identifier: Apache-2.0
package localstore

import (
	"context"
	"database/sql"
	"encoding/hex"
	"errors"
	"strings"
	"unicode"
	"unicode/utf8"

	"github.com/kukuyan/yunpin-ime/protocol"
)

const (
	ContactSource     = "contacts_v1"
	MaxContactRows    = 20_000
	contactCodePrefix = "yunpincontacts "
)

type ContactReading struct {
	Text   string
	Pinyin string
}

type ContactChanges struct {
	Active  int `json:"active"`
	Added   int `json:"added"`
	Removed int `json:"removed"`
}

func (reading ContactReading) Valid() bool {
	length := utf8.RuneCountInString(reading.Text)
	if length < 2 || length > 6 || protocol.CanonicalPhrase(reading.Text) == "" {
		return false
	}
	for _, r := range reading.Text {
		if !unicode.Is(unicode.Han, r) {
			return false
		}
	}
	syllables := strings.Split(reading.Pinyin, " ")
	if len(syllables) != length {
		return false
	}
	for _, syllable := range syllables {
		if len(syllable) == 0 || len(syllable) > 6 {
			return false
		}
		for _, letter := range syllable {
			if letter < 'a' || letter > 'z' {
				return false
			}
		}
	}
	return true
}

// Contact records use the existing encrypted phrase envelope and a reserved
// reading prefix, which gives them independent opaque IDs. The legacy phrase
// view always sees a tombstone. Contact-aware clients read the generation:
// odd means present and even means removed. Old clients can process and
// retain these records without showing a candidate or stalling their cursor.
func validContactPayload(payload PhrasePayload) bool {
	pinyin, reserved := strings.CutPrefix(payload.Pinyin, contactCodePrefix)
	return reserved && payload.Source == ContactSource &&
		(ContactReading{Text: payload.Text, Pinyin: pinyin}).Valid() &&
		!payload.State.Presence.Present && payload.State.Presence.Generation > 0 &&
		!payload.State.Pinned.Value && len(payload.State.Counts) == 0 && payload.LastUsedDay == 0
}

func reservedContactCode(pinyin string) bool {
	return strings.HasPrefix(protocol.CanonicalPinyin(pinyin), contactCodePrefix)
}

func ActiveContact(phrase Phrase) (ContactReading, bool) {
	if phrase.Source != ContactSource || phrase.CRDT.Presence.Generation%2 == 0 {
		return ContactReading{}, false
	}
	payload := PhrasePayload{Text: phrase.Text, Pinyin: phrase.Pinyin, Source: phrase.Source,
		LastUsedDay: phrase.LastUsedDay, State: phrase.CRDT}
	if !validContactPayload(payload) {
		return ContactReading{}, false
	}
	return ContactReading{Text: phrase.Text, Pinyin: strings.TrimPrefix(phrase.Pinyin, contactCodePrefix)}, true
}

func (store *Store) loadContactRecords(ctx context.Context, transaction *sql.Tx) (map[[16]byte]Phrase, error) {
	rows, err := transaction.QueryContext(ctx, `SELECT object_id, nonce, ciphertext FROM encrypted_phrases`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	records := make(map[[16]byte]Phrase)
	for rows.Next() {
		var id, nonce, ciphertext []byte
		if err := rows.Scan(&id, &nonce, &ciphertext); err != nil {
			return nil, err
		}
		if len(id) != 16 {
			return nil, errors.New("invalid local phrase object ID")
		}
		phrase, err := store.open(id, nonce, ciphertext)
		if err != nil {
			return nil, err
		}
		if phrase.Source == ContactSource || reservedContactCode(phrase.Pinyin) {
			records[[16]byte(id)] = phrase
		}
	}
	return records, rows.Err()
}

// ReplaceContacts reconciles the complete contact export in one transaction.
// Only this writer can create new contact generations. Identical input has
// no effect on the phrase store, generation, or outbox.
func (store *Store) ReplaceContacts(ctx context.Context, readings []ContactReading) (ContactChanges, error) {
	if !store.syncEnabled || len(readings) > MaxContactRows {
		return ContactChanges{}, errors.New("contact reconciliation requires a device-bound store and a bounded export")
	}
	wanted := make(map[[16]byte]ContactReading, len(readings))
	for _, reading := range readings {
		if !reading.Valid() {
			return ContactChanges{}, errors.New("invalid contact reading")
		}
		id, err := protocol.OpaqueObjectID(store.idKey[:], reading.Text, contactCodePrefix+reading.Pinyin)
		if err != nil {
			return ContactChanges{}, err
		}
		wanted[id] = reading
	}
	store.mutation.Lock()
	defer store.mutation.Unlock()
	transaction, err := beginImmediateWithRetry(ctx, store.db)
	if err != nil {
		return ContactChanges{}, err
	}
	defer transaction.Rollback()
	current, err := store.loadContactRecords(ctx, transaction)
	if err != nil {
		return ContactChanges{}, err
	}
	changes := ContactChanges{Active: len(wanted)}
	for id, reading := range wanted {
		phrase, exists := current[id]
		if exists && phrase.Source != ContactSource {
			return ContactChanges{}, errors.New("contact identity conflicts with an existing private phrase")
		}
		if _, active := ActiveContact(phrase); active {
			continue
		}
		if !exists {
			phrase = Phrase{Text: reading.Text, Pinyin: contactCodePrefix + reading.Pinyin, Source: ContactSource}
		}
		if err := store.advanceContact(ctx, transaction, id, phrase); err != nil {
			return ContactChanges{}, err
		}
		changes.Added++
	}
	for id, phrase := range current {
		if _, keep := wanted[id]; keep {
			continue
		}
		if _, active := ActiveContact(phrase); active {
			if err := store.advanceContact(ctx, transaction, id, phrase); err != nil {
				return ContactChanges{}, err
			}
			changes.Removed++
		}
	}
	if err := transaction.Commit(); err != nil {
		return ContactChanges{}, err
	}
	return changes, nil
}

func (store *Store) advanceContact(ctx context.Context, transaction *sql.Tx, id [16]byte, phrase Phrase) error {
	generation := phrase.CRDT.Presence.Generation
	if generation == ^uint64(0) {
		return errors.New("contact generation exhausted")
	}
	clock, err := store.nextHLCInTransaction(ctx, transaction)
	if err != nil {
		return err
	}
	phrase.CRDT = protocol.PhraseState{
		ObjectID: hex.EncodeToString(id[:]), Counts: map[string]uint64{},
		Pinned:   protocol.LWWBool{Clock: clock},
		Presence: protocol.Presence{Generation: generation + 1, Clock: clock},
	}
	materializePhrase(&phrase)
	return store.upsertPhraseInTransaction(ctx, transaction, id, phrase, true)
}
