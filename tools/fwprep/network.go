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
// /Library/Preferences/com.apple.networkd.plist (/private/var/preferences on iOS) and fills
// from Apple's configuration on its first run: enable_quic is true there.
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
// the same hosts had answered over TCP. With enable_quic false no process
// tries HTTP/3: TCP and HTTP/2 only, as on a Mac with QUIC turned off.
var networkdSettings = map[string]any{
	"enable_quic":           false,
	"enable_quic_migration": false,
}

const networkdSettingsPath = "private/var/preferences/com.apple.networkd.plist"

// networkdStampPath is touched after networkdSettings were put in place. The app runs
// `fwprep job` again when networkd's file is newer than it (networkd wrote it again).
const networkdStampPath = "private/var/preferences/.idroid-networkd"

// ensureNetworkSettings puts networkdSettings into networkd's settings, keeping every other
// key networkd has there, and writes the file only where a value differs. A root whose
// networkd has not run yet gets a file with only these keys; networkd adds the rest.
func ensureNetworkSettings(root string) error {
	if _, err := os.Stat(filepath.Join(root, "private/var")); err != nil {
		if os.IsNotExist(err) {
			return nil // (no Data volume yet: `fwprep data` makes it)
		}
		return err
	}
	if err := os.MkdirAll(filepath.Join(root, "private/var/preferences"), 0o755); err != nil {
		return err
	}
	path := filepath.Join(root, networkdSettingsPath)
	settings := map[string]any{}
	format := plist.BinaryFormat
	if b, err := os.ReadFile(path); err == nil {
		var doc map[string]any
		f, err := plist.Unmarshal(b, &doc)
		if err == nil && doc != nil {
			settings, format = doc, f
		}
	} else if !os.IsNotExist(err) {
		return fmt.Errorf("read networkd settings: %w", err)
	}
	changed := false
	for k, v := range networkdSettings {
		if cur, ok := settings[k]; !ok || cur != v {
			settings[k] = v
			changed = true
		}
	}
	if changed {
		if format != plist.XMLFormat && format != plist.BinaryFormat {
			format = plist.BinaryFormat
		}
		out, err := plist.Marshal(settings, format)
		if err != nil {
			return fmt.Errorf("marshal networkd settings: %w", err)
		}
		tmp := path + ".tmp"
		if err := os.WriteFile(tmp, out, 0o644); err != nil {
			return fmt.Errorf("write networkd settings: %w", err)
		}
		if err := os.Rename(tmp, path); err != nil {
			os.Remove(tmp)
			return fmt.Errorf("replace networkd settings: %w", err)
		}
		if err := os.Chmod(path, 0o644); err != nil {
			return err
		}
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
