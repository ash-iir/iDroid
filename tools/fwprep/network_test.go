// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"os"
	"path/filepath"
	"testing"
	"time"

	"github.com/blacktop/go-plist"
)

func readPlist(t *testing.T, path string) (map[string]any, int) {
	t.Helper()
	raw, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	var doc map[string]any
	f, err := plist.Unmarshal(raw, &doc)
	if err != nil {
		t.Fatal(err)
	}
	return doc, f
}

func quicOff(t *testing.T, what string, doc map[string]any) {
	t.Helper()
	if doc["enable_quic"] != false || doc["enable_quic_migration"] != false ||
		doc["disable_quic"] != true || doc["disable_quic_race"] != true {
		t.Fatalf("QUIC still on in %s: %v", what, doc)
	}
}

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
	managed := filepath.Join(root, networkdManagedPath)
	run := filepath.Join(root, networkdRunPath)
	// What networkd's settings run writes (XML), and its stamp, as seen on a device.
	xml := func(p string, v any) {
		b, err := plist.Marshal(v, plist.XMLFormat)
		if err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(p, b, 0o644); err != nil {
			t.Fatal(err)
		}
	}
	xml(path, map[string]any{"enable_quic": true, "enable_quic_migration": false,
		"enable_unified_http": true, "enable_http_early_data": true})
	old := time.Date(2026, 12, 10, 20, 43, 52, 0, time.UTC)
	xml(run, map[string]any{"LastAttempt": old, "kNWSettingsKeyLastRun": old})
	// A managed preference of another kind is already there.
	if err := os.MkdirAll(filepath.Dir(managed), 0o755); err != nil {
		t.Fatal(err)
	}
	start := time.Now().Add(-2 * time.Second)
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	doc, f := readPlist(t, path)
	quicOff(t, "networkd's file", doc)
	if doc["enable_unified_http"] != true || doc["enable_http_early_data"] != true {
		t.Fatalf("networkd's other settings lost: %v", doc)
	}
	if f != plist.XMLFormat {
		t.Fatalf("networkd's file changed format: %d", f)
	}
	mdoc, _ := readPlist(t, managed)
	quicOff(t, "the managed copy", mdoc)
	if len(mdoc) != len(networkdSettings) {
		t.Fatalf("managed copy: %v", mdoc)
	}
	rdoc, _ := readPlist(t, run)
	last, ok := rdoc["kNWSettingsKeyLastRun"].(time.Time)
	if !ok || last.Before(start) {
		t.Fatalf("settings run not put off: %v", rdoc)
	}
	if rdoc["LastAttempt"] == nil {
		t.Fatalf("networkd's run stamps lost: %v", rdoc)
	}
	if !sameValue(rdoc["kNWSettingsKeyFrequencySeconds"], networkdRunFrequency) {
		t.Fatalf("settings run frequency: %v", rdoc)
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
	// Already in place: the settings files are left alone.
	before := st.ModTime()
	mst, _ := os.Stat(managed)
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	if st, _ := os.Stat(path); !st.ModTime().Equal(before) {
		t.Fatal("settings rewritten although unchanged")
	}
	if st, _ := os.Stat(managed); !st.ModTime().Equal(mst.ModTime()) {
		t.Fatal("managed copy rewritten although unchanged")
	}
	// networkd turned QUIC on again: put back off, in both files.
	xml(path, map[string]any{"enable_quic": true, "enable_quic_migration": false})
	os.Remove(managed)
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	doc, _ = readPlist(t, path)
	quicOff(t, "networkd's rewritten file", doc)
	mdoc, _ = readPlist(t, managed)
	quicOff(t, "a removed managed copy", mdoc)
	// A root whose networkd has not run: files with only these keys.
	os.Remove(path)
	os.Remove(run)
	if err := ensureNetworkSettings(root); err != nil {
		t.Fatal(err)
	}
	if doc, _ := readPlist(t, path); len(doc) != len(networkdSettings) || doc["enable_quic"] != false {
		t.Fatalf("fresh settings: %v", doc)
	}
	if rdoc, _ := readPlist(t, run); len(rdoc) != 2 {
		t.Fatalf("fresh settings run stamp: %v", rdoc)
	}
}
