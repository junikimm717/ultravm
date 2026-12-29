// SPDX-License-Identifier: GPL-2.0-only
// Tests of the transfer of files. The stand-in for the VM works with real files of this computer,
// so everything happens in temporary directories.

package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"context"
	"crypto/rand"
	"encoding/binary"
	"encoding/json"
	"io"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"testing"
	"time"
)

type visitorFiles struct {
	t     *testing.T
	site  site
	token string
}

func startFiles(t *testing.T) (visitorFiles, *browser) {
	s := startSite(t, fakeInstallation(t), nil)
	b := visit(t, s, nil)
	b.waitFor("$")
	return visitorFiles{t, s, b.started.Session}, b
}

func (v visitorFiles) do(request *http.Request) (int, []byte, http.Header, error) {
	response, err := http.DefaultClient.Do(request)
	if err != nil {
		return 0, nil, nil, err
	}
	defer response.Body.Close()
	body, err := io.ReadAll(response.Body)
	return response.StatusCode, body, response.Header, err
}

func (v visitorFiles) upload(file string, offset int, last bool, data []byte) (int, string) {
	v.t.Helper()
	query := url.Values{"path": {file}, "offset": {strconv.Itoa(offset)}}
	if last {
		query.Set("last", "")
	}
	address := v.site.URL + "/files/upload?" + query.Encode()
	request, _ := http.NewRequest(http.MethodPost, address, bytes.NewReader(data))
	request.Header.Set(sessionHeader, v.token)
	status, body, _, err := v.do(request)
	if err != nil {
		v.t.Fatal(err)
	}
	return status, string(body)
}

func (v visitorFiles) downloadRequest(file string) *http.Request {
	form := url.Values{"session": {v.token}, "path": {file}}
	request, _ := http.NewRequest(http.MethodPost, v.site.URL+"/files/download",
		strings.NewReader(form.Encode()))
	request.Header.Set("Content-Type", "application/x-www-form-urlencoded")
	return request
}

func (v visitorFiles) list(folder string) (int, fileListing, string) {
	v.t.Helper()
	address := v.site.URL + "/files/list?path=" + url.QueryEscape(folder)
	request, _ := http.NewRequest(http.MethodGet, address, nil)
	request.Header.Set(sessionHeader, v.token)
	status, body, _, err := v.do(request)
	if err != nil {
		v.t.Fatal(err)
	}
	var listing fileListing
	json.Unmarshal(body, &listing)
	return status, listing, string(body)
}

func TestUploadAndDownload(t *testing.T) {
	t.Parallel()
	v, _ := startFiles(t)
	data := make([]byte, 5<<20+123)
	rand.Read(data)
	file := filepath.Join(t.TempDir(), "new folder", "größe 'x'\n.bin")
	const cut = 3 << 20
	v.upload(file, 0, false, data[:cut])
	if _, err := os.Stat(file); err == nil {
		t.Error("the file has its name before it is complete")
	}
	v.upload(file, cut, false, data[cut:cut+1000]) // this part is sent twice
	if status, text := v.upload(file, cut, true, data[cut:]); status != http.StatusNoContent {
		t.Fatalf("status %d: %s", status, text)
	}
	if written, err := os.ReadFile(file); err != nil || !bytes.Equal(written, data) {
		t.Errorf("%v, or the contents differ", err)
	}
	status, body, header, err := v.do(v.downloadRequest(file))
	if err != nil || status != http.StatusOK || !bytes.Equal(body, data) {
		t.Errorf("status %d, %d bytes, %v", status, len(body), err)
	}
	if header.Get("Content-Length") != strconv.Itoa(len(data)) ||
		!strings.HasPrefix(header.Get("Content-Disposition"), "attachment") {
		t.Errorf("headers: %v", header)
	}
	if status, text := v.upload(file+"2", 100, true, []byte("x")); status == http.StatusNoContent {
		t.Errorf("a part without the earlier ones was accepted: %s", text)
	}
}

func TestDownloadFolder(t *testing.T) {
	t.Parallel()
	v, _ := startFiles(t)
	folder := filepath.Join(t.TempDir(), "project")
	os.MkdirAll(filepath.Join(folder, "sub"), 0o755)
	os.WriteFile(filepath.Join(folder, "sub/a.txt"), []byte("hello"), 0o644)
	_, body, header, err := v.do(v.downloadRequest(folder))
	if err != nil || !strings.Contains(header.Get("Content-Disposition"), "project.tar.gz") {
		t.Fatalf("%v, %v", err, header)
	}
	unpacked, err := gzip.NewReader(bytes.NewReader(body))
	if err != nil {
		t.Fatal(err)
	}
	archive := tar.NewReader(unpacked)
	for {
		entry, err := archive.Next()
		if err != nil {
			t.Fatalf("the file is not in the archive: %v", err)
		}
		if entry.Name == "project/sub/a.txt" {
			break
		}
	}
}

func TestListing(t *testing.T) {
	t.Parallel()
	v, b := startFiles(t)
	folder := t.TempDir()
	os.Mkdir(filepath.Join(folder, "zoo"), 0o755)
	for _, name := range []string{"B", "a", "with\nline", "-n", "ünï"} {
		os.WriteFile(filepath.Join(folder, name), []byte("12345"), 0o644)
	}
	b.press("cd " + folder + "; echo mo''ved\n")
	b.waitFor("moved")
	status, listing, _ := v.list("") // where the terminal is
	if status != http.StatusOK || listing.Path != folder {
		t.Fatalf("status %d, path %q, want %q", status, listing.Path, folder)
	}
	var names []string
	for _, entry := range listing.Entries {
		names = append(names, entry.Name)
	}
	if got := strings.Join(names, "|"); got != "zoo|-n|a|B|with\nline|ünï" {
		t.Errorf("names: %q", got)
	}
	if first, second := listing.Entries[0], listing.Entries[1]; !first.IsFolder ||
		second.IsFolder || second.Size != 5 || time.Now().Unix()-int64(second.Changed) > 60 {
		t.Errorf("wrong: %+v", listing.Entries[:2])
	}
	if status, _, text := v.list("/no/such"); status != http.StatusUnprocessableEntity ||
		!strings.Contains(text, "/no/such") {
		t.Errorf("a missing folder: status %d, %q", status, text)
	}
	if status, _, _ := v.list("relative"); status != http.StatusBadRequest {
		t.Errorf("a relative path: status %d", status)
	}
}

func TestFilesNeedTheToken(t *testing.T) {
	t.Parallel()
	v, _ := startFiles(t)
	request := v.downloadRequest("/etc/hostname")
	request.Header.Set("Origin", "https://elsewhere.example")
	if status, _, _, _ := v.do(request); status != http.StatusForbidden {
		t.Errorf("a page of another site: status %d", status)
	}
	v.token = "guessed"
	if status, _, _ := v.list("/"); status != http.StatusNotFound {
		t.Errorf("a guessed token: status %d", status)
	}
	if status, _, _, _ := v.do(v.downloadRequest("/etc/hostname")); status != http.StatusNotFound {
		t.Errorf("a guessed token: status %d", status)
	}
}

func TestBrokenUploadLeavesNoFile(t *testing.T) {
	t.Parallel()
	v, _ := startFiles(t)
	file := filepath.Join(t.TempDir(), "file")
	ctx, cancel := context.WithCancel(context.Background())
	reader, writer := io.Pipe()
	address := v.site.URL + "/files/upload?last&offset=0&path=" + url.QueryEscape(file)
	request, _ := http.NewRequestWithContext(ctx, http.MethodPost, address, reader)
	request.Header.Set(sessionHeader, v.token)
	request.ContentLength = 1 << 20
	go func() {
		writer.Write(make([]byte, 100_000))
		cancel()
		writer.CloseWithError(io.ErrUnexpectedEOF)
	}()
	v.do(request)
	eventually(t, "its command ends", func() bool { return v.site.only(t).guest.running() == 1 })
	if _, err := os.Stat(file); err == nil {
		t.Error("half of a file looks like a whole one")
	}
}

func TestStalledDownloadsDoNotDisturbTheTerminal(t *testing.T) {
	t.Parallel()
	v, b := startFiles(t)
	file := filepath.Join(t.TempDir(), "big")
	if err := os.WriteFile(file, nil, 0o644); err != nil {
		t.Fatal(err)
	}
	os.Truncate(file, 10<<30)
	ctx, cancel := context.WithCancel(context.Background())
	defer cancel()
	for i := range muxStreams - 1 {
		response, err := http.DefaultClient.Do(v.downloadRequest(file).WithContext(ctx))
		if err != nil || response.StatusCode != http.StatusOK {
			t.Fatalf("download %d: %v", i, err)
		}
		defer response.Body.Close() // but nobody reads it
	}
	start := time.Now()
	b.press("echo qui''ck\n")
	b.waitFor("quick")
	if elapsed := time.Since(start); elapsed > 500*time.Millisecond {
		t.Errorf("the terminal took %v", elapsed)
	}
	if status, _, _ := v.list("/"); status != http.StatusServiceUnavailable {
		t.Errorf("one more command than possible: status %d", status)
	}
	cancel()
	eventually(t, "there is room again", func() bool {
		status, _, _ := v.list("/")
		return status == http.StatusOK
	})
}

type nowhere struct{ io.Writer }

func (nowhere) Close() error { return nil }

func TestNonsenseFromTheVM(t *testing.T) {
	t.Parallel()
	frame := func(kind, stream byte, length uint32, payload string) string {
		header := binary.LittleEndian.AppendUint32([]byte{kind, stream}, length)
		return string(header) + payload
	}
	full := frame(muxOutput, 0, muxMaxPayload, strings.Repeat("x", muxMaxPayload))
	exit := frame(muxExit, 0, 4, "\x00\x00\x00\x00")
	for name, input := range map[string]string{
		"stream that does not run":  frame(muxOutput, 3, 1, "x"),
		"stream that cannot exist":  frame(muxOutput, 200, 1, "x"),
		"frame that is too long":    frame(muxOutput, 0, 1<<31, "x"),
		"unknown type":              frame('?', 0, 4, "xxxx"),
		"window grows":              frame(muxPassedOn, 0, 4, "\xff\xff\xff\xff"),
		"exit without a status":     frame(muxExit, 0, 0, ""),
		"output after the exit":     exit + frame(muxOutput, 0, 1, "x"),
		"more than fits the window": full + full + full,
	} {
		g, terminal := newGuest(nowhere{io.Discard}, terminalSize{24, 80})
		err := g.receiveFrames(strings.NewReader(input))
		if err != errGuestProtocol {
			t.Errorf("%s: %v", name, err)
		}
		if len(terminal.output) > muxWindow {
			t.Errorf("%s: %d bytes are kept", name, len(terminal.output))
		}
	}
}
