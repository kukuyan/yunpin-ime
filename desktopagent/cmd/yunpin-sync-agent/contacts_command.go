// SPDX-License-Identifier: Apache-2.0
package main

import (
	"context"
	"errors"
	"flag"

	"github.com/kukuyan/yunpin-ime/desktopagent"
	"github.com/kukuyan/yunpin-ime/localstore"
	"github.com/kukuyan/yunpin-ime/syncclient"
)

const contactsUsage = "usage: yunpin-sync-agent contacts <update --file <export>|clear> [--sync [--publisher-only]]"

func commandContacts(ctx context.Context, defaults desktopagent.Paths, arguments []string) error {
	if len(arguments) == 0 {
		return errors.New(contactsUsage)
	}
	mode := arguments[0]
	if mode != "update" && mode != "clear" {
		return errors.New(contactsUsage)
	}
	set := flag.NewFlagSet("contacts "+mode, flag.ContinueOnError)
	common := addCommonFlags(set, defaults)
	synchronize := set.Bool("sync", false, "send the queued delta using the configured encrypted sync profile")
	publisherOnly := set.Bool("publisher-only", false, "send the delta without publishing a local input snapshot")
	var path *string
	if mode == "update" {
		path = set.String("file", "", "absolute path to the complete read-only contact export")
	}
	if err := parse(set, arguments[1:]); err != nil {
		return err
	}
	if *publisherOnly && !*synchronize {
		return errors.New("--publisher-only requires --sync")
	}
	_, agent, err := common.components()
	if err != nil {
		return err
	}
	var update desktopagent.ContactUpdate
	err = desktopagent.WithProcessLock(common.lock, func() error {
		var readings []localstore.ContactReading
		if path != nil {
			readings, err = desktopagent.ReadContactExport(*path)
			if err != nil {
				return err
			}
		}
		if *publisherOnly {
			agent.SnapshotPath = ""
		}
		var snapshotErr error
		update, snapshotErr = agent.UpdateContacts(ctx, readings)
		if !*synchronize || update.PendingUploads == 0 {
			return snapshotErr
		}
		// The regular sync schedule remains responsible for ingesting learning.
		// A slow or unavailable input host must not block the encrypted outbox.
		agent.NativeEventsPath = ""
		agent.RimeUserDBExportPath = ""
		agent.SnapshotPath = ""
		for range (localstore.MaxContactRows / 1024) + 2 {
			if _, err = agent.SyncOnce(ctx); !errors.Is(err, syncclient.ErrRoundLimit) {
				if err == nil {
					update.PendingUploads = 0
				}
				return errors.Join(snapshotErr, err)
			}
		}
		return errors.Join(snapshotErr, err)
	})
	if err != nil {
		return err
	}
	return writeJSON(update)
}
