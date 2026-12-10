// SPDX-License-Identifier: GPL-3.0-or-later

package main

import (
	"fmt"
	"os"
	"path/filepath"
	"time"

	"github.com/blacktop/go-plist"
)

// Network.framework's settings (nw_settings), which networkd keeps in
// /Library/Preferences/com.apple.networkd.plist (/private/var/preferences on iOS).
//
// QUIC does not work in the guest (ikernel refuses UDP to port 443: QUIC's path migration
// needs NECP flow registrations it lacks, and Network.framework's UDP sockets ask for
// options it does not carry). Once a host has answered with Alt-Svc: h3, CFNetwork keeps it
// (HTTPStorages alt_services) and later requests to that host go out as "quic-connection"
// alone, with no TCP race: the task fails with "Network is unreachable", "Network is down"
// or "Protocol not available", and CFNetwork reports -1009 "The Internet connection appears
// to be offline" while the path is satisfied. Seen on a device for geod's
// gspe35-ssl.ls.apple.com/geo_manifest and gspe21-ssl.ls.apple.com (Maps: no internet) and
// the App Store's amp-api-edge.apps.apple.com (App Store: cannot connect), right after
// the same hosts had answered over TCP. With QUIC off no process tries HTTP/3: TCP and
// HTTP/2 only, as on a Mac with QUIC turned off ("QUIC is disabled, cannot create QUIC
// connection" in libnetwork).
//
// networkd writes that file again on its own: its "remote settings" run (networknomicon,
// stamped kNWSettingsKeyLastRun in com.apple.networkd.networknomicon.plist) samples
// enable_quic from Apple's defaults and rewrites the whole file. On a device a file fwprep
// had set at 21:43:49 held enable_quic true again at 21:43:52, with the networknomicon
// stamp of the same second. So QUIC is turned off in three places:
//   - the same keys in the managed copy, /Library/Managed Preferences/mobile/
//     com.apple.networkd.plist (libnetwork reads it beside the other file:
//     "NetworkdManagedSettingsChanged"; on the root /Library/Managed Preferences/mobile
//     links to /private/var/Managed Preferences/mobile). networkd only reads it.
//   - networkd's own file, as before, for what it reads before its run.
//   - networkd's run is put off: kNWSettingsKeyLastRun now and kNWSettingsKeyFrequencySeconds
//     a year, so it skips ("last settings configuration attempt was at …, skipping") and
//     leaves the file as fwprep wrote it.
var networkdSettings = map[string]any{
	"enable_quic":           false,
	"enable_quic_migration": false,
	"disable_quic":          true,
	"disable_quic_race":     true,
}

const networkdSettingsPath = "private/var/preferences/com.apple.networkd.plist"

// networkdManagedPath is libnetwork's /Library/Managed Preferences/mobile/com.apple.networkd.plist.
const networkdManagedPath = "private/var/Managed Preferences/mobile/com.apple.networkd.plist"

// networkdRunPath is where networkd stamps its remote settings run.
const networkdRunPath = "private/var/preferences/com.apple.networkd.networknomicon.plist"

// networkdRunFrequency is how long networkd waits between its remote settings runs here.
const networkdRunFrequency = 365 * 24 * 60 * 60

// networkdStampPath is touched after networkdSettings were put in place. The app runs
// `fwprep job` again when networkd's file is newer than it (networkd wrote it again) or the
// managed copy is missing.
const networkdStampPath = "private/var/preferences/.idroid-networkd"

// ensureNetworkSettings puts networkdSettings into networkd's settings and their managed
// copy, keeping every other key there, puts networkd's remote settings run off, and writes
// a file only where a value differs. A root whose networkd has not run yet gets files with
// only these keys; networkd adds the rest.
func ensureNetworkSettings(root string) error {
	if _, err := os.Stat(filepath.Join(root, "private/var")); err != nil {
		if os.IsNotExist(err) {
			return nil // (no Data volume yet: `fwprep data` makes it)
		}
		return err
	}
	path := filepath.Join(root, networkdSettingsPath)
	if err := mergePlist(path, networkdSettings); err != nil {
		return fmt.Errorf("networkd settings: %w", err)
	}
	if err := mergePlist(filepath.Join(root, networkdManagedPath), networkdSettings); err != nil {
		return fmt.Errorf("managed networkd settings: %w", err)
	}
	if err := mergePlist(filepath.Join(root, networkdRunPath), map[string]any{
		"kNWSettingsKeyLastRun":          time.Now().UTC().Truncate(time.Second),
		"kNWSettingsKeyFrequencySeconds": networkdRunFrequency,
	}); err != nil {
		return fmt.Errorf("networkd settings run: %w", err)
	}
	stamp := filepath.Join(root, networkdStampPath)
	if err := touch(stamp); err != nil {
		return err
	}
	// The stamp must not be older than the file it vouches for (coarse file times).
	if st, err := os.Stat(path); err == nil {
		if sst, err := os.Stat(stamp); err == nil && sst.ModTime().Before(st.ModTime()) {
			t := st.ModTime().Add(time.Second)
			return os.Chtimes(stamp, t, t)
		}
	}
	return nil
}

// mergePlist sets keys in the property list at path, keeping its other keys and its format
// (a new one is binary), and writes it only where a value differs. Dates count as equal
// to the second; a time.Time value is always written (it is a stamp).
func mergePlist(path string, keys map[string]any) error {
	if err := os.MkdirAll(filepath.Dir(path), 0o755); err != nil {
		return err
	}
	doc := map[string]any{}
	format := plist.BinaryFormat
	if b, err := os.ReadFile(path); err == nil {
		var cur map[string]any
		f, err := plist.Unmarshal(b, &cur)
		if err == nil && cur != nil {
			doc, format = cur, f
		}
	} else if !os.IsNotExist(err) {
		return err
	}
	changed := false
	for k, v := range keys {
		cur, ok := doc[k]
		if _, stamp := v.(time.Time); stamp || !ok || !sameValue(cur, v) {
			doc[k] = v
			changed = true
		}
	}
	if !changed {
		return nil
	}
	if format != plist.XMLFormat && format != plist.BinaryFormat {
		format = plist.BinaryFormat
	}
	out, err := plist.Marshal(doc, format)
	if err != nil {
		return err
	}
	tmp := path + ".tmp"
	if err := os.WriteFile(tmp, out, 0o644); err != nil {
		return err
	}
	if err := os.Rename(tmp, path); err != nil {
		os.Remove(tmp)
		return err
	}
	return os.Chmod(path, 0o644)
}

// sameValue compares plist scalars; integers compare by value whatever their Go type.
func sameValue(a, b any) bool {
	toInt := func(v any) (int64, bool) {
		switch n := v.(type) {
		case int:
			return int64(n), true
		case int64:
			return n, true
		case uint64:
			return int64(n), true
		case int32:
			return int64(n), true
		}
		return 0, false
	}
	if x, ok := toInt(a); ok {
		if y, ok := toInt(b); ok {
			return x == y
		}
	}
	return a == b
}
