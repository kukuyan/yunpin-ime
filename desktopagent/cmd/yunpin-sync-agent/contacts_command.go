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

const contactsUsage = "usage: yunpin-sync-agent contacts <update --file <export>|clear> [--sync]"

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
	var path *string
	if mode == "update" {
		path = set.String("file", "", "absolute path to the complete read-only contact export")
	}
	if err := parse(set, arguments[1:]); err != nil {
		return err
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
		update, err = agent.UpdateContacts(ctx, readings)
		if err != nil || !*synchronize || update.PendingUploads == 0 {
			return err
		}
		// The regular sync schedule remains responsible for ingesting learning.
		agent.NativeEventsPath = ""
		agent.RimeUserDBExportPath = ""
		for range (localstore.MaxContactRows / 1024) + 2 {
			if _, err = agent.SyncOnce(ctx); !errors.Is(err, syncclient.ErrRoundLimit) {
				if err == nil {
					update.PendingUploads = 0
				}
				return err
			}
		}
		return err
	})
	if err != nil {
		return err
	}
	return writeJSON(update)
}
