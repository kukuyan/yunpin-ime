// SPDX-License-Identifier: Apache-2.0
package desktopagent

import (
	"bufio"
	"context"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"

	"github.com/kukuyan/yunpin-ime/localstore"
)

const maxContactExportBytes = 2 << 20

type ContactUpdate struct {
	localstore.ContactChanges
	PendingUploads   uint64 `json:"pending_uploads"`
	SnapshotRows     int    `json:"snapshot_rows"`
	SnapshotChanged  bool   `json:"snapshot_changed"`
	SnapshotReloaded bool   `json:"snapshot_reloaded"`
}

// ReadContactExport reads a complete producer-owned export. It never reports a
// name, reading or account label, including when a row is malformed.
func ReadContactExport(path string) ([]localstore.ContactReading, error) {
	if !filepath.IsAbs(path) {
		return nil, errors.New("contact export path must be absolute")
	}
	info, err := os.Lstat(path)
	if err != nil || !info.Mode().IsRegular() || info.Size() > maxContactExportBytes {
		return nil, errors.New("contact export must be a readable bounded regular file")
	}
	file, err := os.Open(path)
	if err != nil {
		return nil, errors.New("cannot open contact export")
	}
	defer file.Close()
	opened, err := file.Stat()
	if err != nil || !os.SameFile(info, opened) {
		return nil, errors.New("contact export changed while opening")
	}
	limited := &io.LimitedReader{R: file, N: maxContactExportBytes + 1}
	readings, err := parseContactExport(limited)
	if limited.N == 0 {
		return nil, errors.New("contact export exceeds the size limit")
	}
	if err != nil {
		return nil, err
	}
	current, err := file.Stat()
	if err != nil || current.Size() != opened.Size() || !current.ModTime().Equal(opened.ModTime()) {
		return nil, errors.New("contact export changed while reading")
	}
	return readings, nil
}

func parseContactExport(reader io.Reader) ([]localstore.ContactReading, error) {
	scanner := bufio.NewScanner(reader)
	scanner.Buffer(make([]byte, 256), 1024)
	if !scanner.Scan() || !strings.HasPrefix(strings.TrimPrefix(scanner.Text(), "\ufeff"), "#") {
		return nil, errors.New("contact export is missing its comment header")
	}
	var readings []localstore.ContactReading
	for scanner.Scan() {
		if len(readings) >= localstore.MaxContactRows {
			return nil, errors.New("contact export exceeds the row limit")
		}
		fields := strings.Split(scanner.Text(), "\t")
		if len(fields) != 3 || (fields[2] != "Google" && fields[2] != "iCloud") {
			return nil, fmt.Errorf("invalid contact export row %d", len(readings)+2)
		}
		reading := localstore.ContactReading{Text: fields[0], Pinyin: fields[1]}
		if !reading.Valid() {
			return nil, fmt.Errorf("invalid contact export row %d", len(readings)+2)
		}
		readings = append(readings, reading)
	}
	if scanner.Err() != nil {
		return nil, errors.New("cannot read complete contact export")
	}
	return readings, nil
}

// UpdateContacts commits a source-only delta and immediately republishes the
// private input snapshot. Sync drains the existing outbox independently.
func (agent Agent) UpdateContacts(ctx context.Context, readings []localstore.ContactReading) (ContactUpdate, error) {
	var update ContactUpdate
	err := agent.withPrivateStore(ctx, func(store *localstore.Store) error {
		changes, err := store.ReplaceContacts(ctx, readings)
		if err != nil {
			return err
		}
		update.ContactChanges = changes
		if update.PendingUploads, err = store.PendingEventCount(ctx); err != nil {
			return err
		}
		var change VocabularyChange
		err = agent.republishSnapshot(ctx, store, &change)
		update.SnapshotRows = change.SnapshotRows
		update.SnapshotChanged = change.SnapshotChanged
		update.SnapshotReloaded = change.SnapshotReloaded
		return err
	})
	return update, err
}
