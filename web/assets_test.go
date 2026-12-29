// SPDX-License-Identifier: GPL-2.0-only
// Tests that visitors never get files of different versions.

package main

import (
	"io"
	"io/fs"
	"net/http"
	"regexp"
	"strings"
	"testing"
	"testing/fstest"
)

func get(t *testing.T, url string) (*http.Response, string) {
	t.Helper()
	response, err := http.Get(url)
	if err != nil {
		t.Fatal(err)
	}
	defer response.Body.Close()
	body, err := io.ReadAll(response.Body)
	if err != nil {
		t.Fatal(err)
	}
	return response, string(body)
}

func TestFilesOfThePageHaveAVersion(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	response, page := get(t, s.URL+"/")
	if response.Header.Get("Cache-Control") != "no-store" {
		t.Error("the page itself can be kept")
	}
	references := regexp.MustCompile(`(?:href|src)="([^"]+)"`).FindAllStringSubmatch(page, -1)
	if len(references) < 4 {
		t.Fatalf("only %d references in the page", len(references))
	}
	for _, reference := range references {
		response, _ := get(t, s.URL+"/"+reference[1])
		if response.StatusCode != http.StatusOK {
			t.Errorf("%s: status %d", reference[1], response.StatusCode)
		}
		if !strings.Contains(response.Header.Get("Cache-Control"), "immutable") {
			t.Errorf("%s: %q", reference[1], response.Header.Get("Cache-Control"))
		}
	}
	for _, path := range []string{
		"/app.js", "/assets/app.js", "/assets/0123456789abcdef/app.js", "/index.html",
	} {
		if response, _ := get(t, s.URL+path); response.StatusCode != http.StatusNotFound {
			t.Errorf("%s, which has no or another version: status %d", path, response.StatusCode)
		}
	}
}

func TestFilesAreCompressed(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	_, page := get(t, s.URL+"/")
	path := regexp.MustCompile(`assets/[0-9a-f]+/xterm/xterm.mjs`).FindString(page)
	want, err := fs.ReadFile(pageFiles(), "xterm/xterm.mjs")
	if err != nil {
		t.Fatal(err)
	}
	for range 2 { // the second one is remembered
		response, body := get(t, s.URL+"/"+path) // unpacks it, and removes the length for that
		if !response.Uncompressed || body != string(want) {
			t.Errorf("compressed: %t, %d bytes of %d", response.Uncompressed, len(body), len(want))
		}
		if !strings.HasPrefix(response.Header.Get("Content-Type"), "text/javascript") {
			t.Errorf("sent as %q", response.Header.Get("Content-Type"))
		}
	}
}

func TestVersionChangesWithEveryFile(t *testing.T) {
	t.Parallel()
	seen := map[string]bool{}
	for _, files := range []fstest.MapFS{
		{"a.js": {Data: []byte("1")}, "b.js": {Data: []byte("2")}},
		{"a.js": {Data: []byte("1")}, "b.js": {Data: []byte("3")}},
		{"a.js": {Data: []byte("1")}, "c.js": {Data: []byte("2")}},
	} {
		version, err := checksum(files)
		if err != nil || seen[version] {
			t.Errorf("version %s: %v, or the same as before", version, err)
		}
		seen[version] = true
	}
}
