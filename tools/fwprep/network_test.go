// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestEnsureNetworkSettings(t *testing.T) {
	root := t.TempDir()
	// No Data volume: nothing to do.
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	if _, err := os.Stat(filepath.Join(root, networkdSettingsPath)); !os.IsNotExist(err) {
		t.Fatalf("settings written without a Data volume: %v", err)
	}
	prefs := filepath.Join(root, "private/var/preferences")
	if err := os.MkdirAll(prefs, 0o755); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(root, networkdSettingsPath)
	// What networkd writes on its first run.
	if err := writePlist(path, map[string]any{"enable_quic": true, "enable_quic_migration": false,
		"enable_unified_http": true, "enable_http_early_data": true}); err != nil {
		t.Fatal(err)
	}
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	read := func() map[string]any {
		raw, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		var doc map[string]any
		if _, err := plist.Unmarshal(raw, &doc); err != nil {
			t.Fatal(err)
		}
		return doc
	}
	doc := read()
	if doc["enable_quic"] != false || doc["enable_quic_migration"] != false {
		t.Fatalf("QUIC still on: %v", doc)
	}
	if doc["enable_unified_http"] != true || doc["enable_http_early_data"] != true {
		t.Fatalf("networkd's other settings lost: %v", doc)
	}
	st, err := os.Stat(path)
	if err != nil {
		t.Fatal(err)
	}
	sst, err := os.Stat(filepath.Join(root, networkdStampPath))
	if err != nil {
		t.Fatal(err)
	}
	if sst.ModTime().Before(st.ModTime()) {
		t.Fatalf("stamp %v older than settings %v", sst.ModTime(), st.ModTime())
	}
	// Already in place: the file is left alone.
	before := st.ModTime()
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	if st, _ := os.Stat(path); !st.ModTime().Equal(before) {
		t.Fatal("settings rewritten although unchanged")
	}
	// A root whose networkd has not run: a file with only these keys.
	os.Remove(path)
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	if doc := read(); len(doc) != len(networkdSettings) || doc["enable_quic"] != false {
		t.Fatalf("fresh settings: %v", doc)
	}
}
