// SPDX-License-Identifier: GPL-2.0-only
// Lets visitors list, upload and download the files of their VM. Every request has the token of the
// session, and runs a small script in the VM next to the terminal. Nothing is stored on the way.

package main

import (
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"mime"
	"net/http"
	"path"
	"slices"
	"strconv"
	"strings"
	"time"
)

const (
	maxListing    = 1 << 20 // bytes from the VM
	maxEntries    = 2000
	maxPathLength = 4096
	// Cloudflare refuses requests above 100 MB. The page sends larger files in parts.
	maxUploadPart = 64 << 20
	// Without any progress for this long, a transfer ends
	transferTimeout = 30 * time.Second
	sessionHeader   = "X-Session"
)

// Without a path: where the terminal is at the moment.
const listScript = `
cd -- "${1:-$(readlink "/proc/$FVM_TERMINAL_PID/cwd")}" || exit
printf '%s\0' "$PWD"
exec find . -mindepth 1 -maxdepth 1 -printf '%Y/%s/%T@/%f\0'`

// The first line says what follows: a file with its size, or an archive.
const downloadScript = `
if [ -d "$1" ]; then
    echo archive
    exec tar -C "$2" -czf - -- "$3"
fi
[ -e "$1" ] || { echo "$1 does not exist" >&2; exit 1; }
[ -f "$1" ] || { echo "$1 is not a file" >&2; exit 1; }
stat -L -c %s -- "$1" && exec cat -- "$1"`

// A part can be sent again if it failed, so everything after its start is cut off first. The file
// gets its name at the end, when it is complete.
const uploadScript = `
part=$1.uploading
if [ "$2" = 0 ]; then
    mkdir -p -- "$(dirname -- "$1")" && : >"$part" || exit
fi
[ "$(stat -c %s -- "$part")" -ge "$2" ] || { echo "an earlier part is missing" >&2; exit 1; }
truncate -s "$2" -- "$part" && cat >>"$part" || exit
[ "$3" != last ] || mv -f -- "$part" "$1"`

type fileEntry struct {
	Name     string  `json:"name"`
	IsFolder bool    `json:"folder,omitempty"`
	Size     int64   `json:"size"`
	Changed  float64 `json:"changed"` // seconds since 1970
}

type fileListing struct {
	Path     string      `json:"path"`
	Entries  []fileEntry `json:"entries"`
	IsCutOff bool        `json:"cut_off,omitempty"`
}

var errBadPath = errors.New("this is not a path that starts with /")

func cleanPath(text string) (string, error) {
	hasZero := strings.Contains(text, "\x00") // cannot be part of an argument
	if len(text) > maxPathLength || !strings.HasPrefix(text, "/") || hasZero {
		return "", errBadPath
	}
	return path.Clean(text), nil
}

// forSession finds the session of a request, and counts it as activity of the visitor.
func (h *handler) forSession(serve func(http.ResponseWriter, *http.Request, *session),
) http.HandlerFunc {
	return func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Cache-Control", "no-store")
		// Downloads go into an invisible frame of our page, which shows what went wrong
		w.Header().Set("Content-Security-Policy", "default-src 'none'; "+
			"sandbox allow-same-origin; frame-ancestors 'self'")
		if isFromOtherSite(r) {
			refuse(w, http.StatusForbidden, "only for our own page")
			return
		}
		token := r.Header.Get(sessionHeader)
		if token == "" { // a form cannot set headers
			r.Body = http.MaxBytesReader(w, r.Body, 4*maxPathLength)
			token = r.PostFormValue("session")
		}
		known, ok := h.sessions.Load(token)
		if !ok {
			refuse(w, http.StatusNotFound, unknownSession.message)
			return
		}
		serve(w, r, known.(*session))
	}
}

func (s *session) touch() {
	s.mutex.Lock()
	defer s.mutex.Unlock()
	s.lastInput = time.Now()
}

func refuse(w http.ResponseWriter, status int, message string) {
	w.Header().Set("Content-Type", "text/plain; charset=utf-8")
	w.WriteHeader(status)
	io.WriteString(w, message)
}

func (s *session) runScript(script string, arguments ...string) (*guestCommand, error) {
	return s.guest.start(append([]string{"/bin/sh", "-c", script, "sh"}, arguments...)...)
}

// refuseFailure explains why a command in the VM failed, in its own words.
func refuseFailure(w http.ResponseWriter, err error, errorText string) {
	switch {
	case errors.Is(err, errGuestBusy):
		refuse(w, http.StatusServiceUnavailable, err.Error())
	case err != nil:
		refuse(w, http.StatusBadGateway, err.Error())
	default:
		line, _, _ := strings.Cut(strings.TrimSpace(errorText), "\n")
		if line == "" {
			line = "this did not work"
		}
		refuse(w, http.StatusUnprocessableEntity, strings.ToValidUTF8(line, "?"))
	}
}

// ---- listing

func (h *handler) serveListing(w http.ResponseWriter, r *http.Request, s *session) {
	folder := r.URL.Query().Get("path")
	if folder != "" {
		var err error
		if folder, err = cleanPath(folder); err != nil {
			refuse(w, http.StatusBadRequest, err.Error())
			return
		}
	}
	command, err := s.runScript(listScript, folder)
	if err != nil {
		refuseFailure(w, err, "")
		return
	}
	defer command.abandon()
	output, err := io.ReadAll(io.LimitReader(command, maxListing))
	listing := parseListing(output)
	if len(output) < maxListing {
		status, errorText, failure := command.wait()
		if status != 0 || failure != nil {
			refuseFailure(w, failure, errorText)
			return
		}
	} else {
		listing.IsCutOff = true
	}
	if err != nil {
		refuseFailure(w, err, "")
		return
	}
	w.Header().Set("Content-Type", "application/json")
	json.NewEncoder(w).Encode(listing)
}

func parseListing(output []byte) fileListing {
	fields := bytes.Split(output, []byte{0})
	listing := fileListing{Path: string(fields[0]), Entries: []fileEntry{}}
	for _, field := range fields[1:] {
		parts := strings.SplitN(string(field), "/", 4)
		if len(parts) != 4 {
			continue // the end, or cut off
		}
		size, _ := strconv.ParseInt(parts[1], 10, 64)
		changed, _ := strconv.ParseFloat(parts[2], 64)
		listing.Entries = append(listing.Entries, fileEntry{
			Name: parts[3], IsFolder: parts[0] == "d", Size: size, Changed: changed,
		})
	}
	slices.SortFunc(listing.Entries, func(a, b fileEntry) int {
		if a.IsFolder != b.IsFolder {
			if a.IsFolder {
				return -1
			}
			return 1
		}
		return strings.Compare(strings.ToLower(a.Name), strings.ToLower(b.Name))
	})
	if len(listing.Entries) > maxEntries {
		listing.Entries, listing.IsCutOff = listing.Entries[:maxEntries], true
	}
	return listing
}

// ---- downloading

func (h *handler) serveDownload(w http.ResponseWriter, r *http.Request, s *session) {
	file, err := cleanPath(r.PostFormValue("path"))
	if err != nil || file == "/" {
		refuse(w, http.StatusBadRequest, "please choose a file or folder")
		return
	}
	command, err := s.runScript(downloadScript, file, path.Dir(file), path.Base(file))
	if err != nil {
		refuseFailure(w, err, "")
		return
	}
	defer command.abandon()
	output := bufio.NewReaderSize(command, muxMaxPayload)
	kind, err := output.ReadSlice('\n')
	if err != nil {
		_, errorText, failure := command.wait()
		refuseFailure(w, failure, errorText)
		return
	}
	name := path.Base(file)
	isArchive := string(kind) == "archive\n"
	if isArchive {
		name += ".tar.gz"
	} else if size, err := strconv.ParseUint(strings.TrimSpace(string(kind)), 10, 63); err != nil {
		refuse(w, http.StatusBadGateway, errGuestProtocol.Error())
		return
	} else if size > 0 { // some special files say 0 although they have contents
		w.Header().Set("Content-Length", strconv.FormatUint(size, 10))
	}
	w.Header().Set("Content-Type", "application/octet-stream")
	disposition := mime.FormatMediaType("attachment", map[string]string{"filename": name})
	if disposition == "" { // a name that cannot be written
		disposition = "attachment"
	}
	w.Header().Set("Content-Disposition", disposition)
	s.sendDownload(w, command, output, isArchive)
}

// sendDownload breaks the connection if something goes wrong. Otherwise the browser would take the
// part that it got for the whole file.
func (s *session) sendDownload(
	w http.ResponseWriter, command *guestCommand, output io.Reader, isArchive bool,
) {
	controller := http.NewResponseController(w)
	buffer := make([]byte, muxMaxPayload)
	for {
		count, err := output.Read(buffer)
		if count > 0 {
			s.touch()
			controller.SetWriteDeadline(time.Now().Add(transferTimeout))
			if _, err := w.Write(buffer[:count]); err != nil {
				panic(http.ErrAbortHandler)
			}
		}
		if err == io.EOF {
			break
		}
		if err != nil {
			panic(http.ErrAbortHandler)
		}
	}
	controller.SetWriteDeadline(time.Time{}) // the connection can be used again
	status, errorText, err := command.wait()
	hasOnlyChanged := isArchive && status == 1 // a file did while tar was reading it
	if err != nil || (status != 0 && !hasOnlyChanged) {
		log.Printf("#%d: a download failed: %q", s.number, errorText)
		panic(http.ErrAbortHandler)
	}
}

// ---- uploading

// serveUpload takes one part of a file: from the position `offset`, and the last one with `last`.
func (h *handler) serveUpload(w http.ResponseWriter, r *http.Request, s *session) {
	query := r.URL.Query()
	file, err := cleanPath(query.Get("path"))
	offset, offsetErr := strconv.ParseUint(query.Get("offset"), 10, 62)
	if err != nil || offsetErr != nil || file == "/" {
		refuse(w, http.StatusBadRequest, "this is not a place for a file")
		return
	}
	if r.ContentLength < 0 || r.ContentLength > maxUploadPart {
		refuse(w, http.StatusRequestEntityTooLarge,
			fmt.Sprintf("a part can have up to %d MiB", maxUploadPart>>20))
		return
	}
	last := ""
	if query.Has("last") {
		last = "last"
	}
	command, err := s.runScript(uploadScript, file, strconv.FormatUint(offset, 10), last)
	if err != nil {
		refuseFailure(w, err, "")
		return
	}
	defer command.abandon()
	if err := s.receiveUpload(w, r, command); err != nil {
		return // the visitor is gone. The command is ended, so that the file does not look complete
	}
	command.closeInput()
	status, errorText, failure := command.wait()
	if status != 0 || failure != nil {
		refuseFailure(w, failure, errorText)
		return
	}
	w.WriteHeader(http.StatusNoContent)
}

// receiveUpload returns an error if not everything arrived. That the command does not take it is no
// error here: its messages say why.
func (s *session) receiveUpload(
	w http.ResponseWriter, r *http.Request, command *guestCommand,
) error {
	controller := http.NewResponseController(w)
	buffer := make([]byte, muxMaxPayload)
	for {
		controller.SetReadDeadline(time.Now().Add(transferTimeout))
		count, err := r.Body.Read(buffer)
		if count > 0 {
			s.touch()
			if _, err := command.Write(buffer[:count]); err != nil {
				return nil
			}
		}
		if err == io.EOF {
			controller.SetReadDeadline(time.Time{})
			return nil
		}
		if err != nil {
			return err
		}
	}
}
