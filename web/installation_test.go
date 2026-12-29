// SPDX-License-Identifier: GPL-2.0-only
// Tests of the parts that need no server and no VM: finding programs, limits, and reading /proc.

package main

import (
	"net/http"
	"os"
	"path/filepath"
	"strings"
	"testing"
)

func makePrograms(t *testing.T, directory string) {
	t.Helper()
	if err := os.MkdirAll(directory, 0o755); err != nil {
		t.Fatal(err)
	}
	for _, name := range neededPrograms {
		if err := os.WriteFile(filepath.Join(directory, name), nil, 0o755); err != nil {
			t.Fatal(err)
		}
	}
}

func TestNamedDirectoryCanBeAnyPartOfAnInstallation(t *testing.T) {
	t.Parallel()
	for _, sub := range programDirectories {
		top := t.TempDir()
		makePrograms(t, filepath.Join(top, sub))
		found, err := findInstallation(top)
		if err != nil || found.directory != filepath.Join(top, sub) {
			t.Errorf("with programs in %q: found %q, %v", sub, found.directory, err)
		}
	}
}

func TestNamedDirectoryIsNotReplacedByAnother(t *testing.T) {
	t.Parallel()
	directory := t.TempDir()
	_, err := findInstallation(directory)
	if err == nil || !strings.Contains(err.Error(), directory) {
		t.Errorf("an empty directory gives %v", err)
	}
	makePrograms(t, directory)
	os.Remove(filepath.Join(directory, "vmlinux"))
	if _, err := findInstallation(directory); err == nil {
		t.Error("an incomplete installation was accepted")
	}
}

func TestRepositoryIsFoundDuringDevelopment(t *testing.T) {
	t.Parallel()
	directory, ok := repository()
	if !ok {
		t.Fatal("not found, although this was built without -trimpath")
	}
	if _, err := os.Stat(filepath.Join(directory, "CONTRIBUTING.md")); err != nil {
		t.Error(err)
	}
}

func TestFilesNearThePrograms(t *testing.T) {
	t.Parallel()
	top := t.TempDir()
	makePrograms(t, filepath.Join(top, "lib"))
	os.MkdirAll(filepath.Join(top, "images/playground"), 0o755)
	i, _ := findInstallation(top)
	if recipe, ok := i.nearby("images/playground"); !ok || !strings.HasPrefix(recipe, top) {
		t.Errorf("found %q", recipe)
	}
	if other, ok := i.nearby("images/other"); ok {
		t.Errorf("found %q", other)
	}
}

func TestDefaultCapacity(t *testing.T) {
	t.Parallel()
	for _, c := range []struct{ available, perVM, want int }{
		{16000, 1500, 7}, {1000, 1500, 1}, {0, 1500, 1}, {10_000_000, 1500, 100},
	} {
		if got := defaultCapacity(c.available, c.perVM); got != c.want {
			t.Errorf("%d MiB for VMs of %d MiB: %d, want %d", c.available, c.perVM, got, c.want)
		}
	}
}

func TestClientOf(t *testing.T) {
	t.Parallel()
	for _, c := range []struct{ header, value, want string }{
		{"", "198.51.100.7", "192.0.2.1"}, // anybody can send a header
		{"X-Visitor", "198.51.100.7", "198.51.100.7"},
		{"X-Visitor", "::ffff:198.51.100.7", "198.51.100.7"},
		{"X-Visitor", "2001:db8:1:2:3:4:5:6", "2001:db8:1:2::/64"},
		{"X-Visitor", "", "192.0.2.1"},
		{"X-Visitor", "nonsense\n", "unknown"},
	} {
		request := &http.Request{RemoteAddr: "192.0.2.1:1234", Header: http.Header{}}
		request.Header.Set("X-Visitor", c.value)
		if got := clientOf(request, c.header); got != c.want {
			t.Errorf("header %q with %q: %q, want %q", c.header, c.value, got, c.want)
		}
	}
}

func TestReadingProc(t *testing.T) {
	t.Parallel()
	mib, err := memoryField("MemTotal:   2048 kB\nMemFree: 1 kB\n", "MemTotal")
	if mib != 2 || err != nil {
		t.Errorf("%d MiB, %v", mib, err)
	}
	stat := "7 (a) b c) S 1 7 7 0 -1 0 0 0 0 0 150 50 0 0 20 0"
	if seconds := cpuSeconds(stat); seconds != 2 {
		t.Errorf("%v s of CPU time, want 2", seconds)
	}
}
