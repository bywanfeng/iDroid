// SPDX-License-Identifier: GPL-3.0-or-later
package main

import (
	"os"
	"path/filepath"
	"testing"

	"github.com/blacktop/go-plist"
)

func TestRadioJobsReversible(t *testing.T) {
	root := t.TempDir()
	dir := filepath.Join(root, "System/Library/xpc")
	if err := os.MkdirAll(dir, 0755); err != nil {
		t.Fatal(err)
	}
	path := filepath.Join(dir, "launchd.plist")
	jobs := map[string]any{}
	labels := []string{"com.apple.bluetoothuserd", "com.apple.wifip2pd", "com.apple.rapportd"}
	for _, label := range labels {
		jobs[label] = map[string]any{"Label": label, "RunAtLoad": true, "KeepAlive": true, "MachServices": map[string]any{label: true}}
	}
	raw, err := plist.Marshal(map[string]any{"LaunchDaemons": jobs}, plist.BinaryFormat)
	if err != nil {
		t.Fatal(err)
	}
	if err := os.WriteFile(path, raw, 0644); err != nil {
		t.Fatal(err)
	}
	read := func(path string) map[string]any {
		b, err := os.ReadFile(path)
		if err != nil {
			t.Fatal(err)
		}
		var m map[string]any
		if _, err := plist.Unmarshal(b, &m); err != nil {
			t.Fatal(err)
		}
		return m
	}
	for _, radio := range []bool{false, true, true, false} {
		if err := disableDaemonsForRadio(dir, false, radio); err != nil {
			t.Fatal(err)
		}
		if err := pruneLaunchdCacheForRadio(root, radio); err != nil {
			t.Fatal(err)
		}
		disabled := read(filepath.Join(dir, "disabled.plist"))
		jobs := read(path)["LaunchDaemons"].(map[string]any)
		for _, label := range labels {
			job, present := jobs[label].(map[string]any)
			if present != radio || (disabled[label] == true) == radio {
				t.Fatalf("%s radio=%v present=%v disabled=%v", label, radio, present, disabled[label])
			}
			if radio && (job["MachServices"] == nil || job["RunAtLoad"] != nil || job["KeepAlive"] != nil) {
				t.Fatalf("%s is not on demand", label)
			}
		}
	}
	orig, err := os.ReadFile(path + ".orig")
	if err != nil || string(orig) != string(raw) {
		t.Fatal("firmware backup changed")
	}
}
