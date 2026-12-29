// SPDX-License-Identifier: GPL-2.0-only
// Starts a session with an ordinary request, and answers with what the terminal shows first.
//
// Opening a WebSocket can take much longer than a request: 350 ms instead of 20 ms through
// Cloudflare. So the page does both at once, and the WebSocket continues the session once it is
// open. If this request fails, the page starts the session through the WebSocket instead.

package main

import (
	"encoding/json"
	"net/http"
	"net/url"
	"time"
)

const (
	maxRequest = 1000 // bytes
	// The first screen is complete when nothing has followed for this long
	quietAfterFirstOutput = 10 * time.Millisecond
	longestQuickStart     = 500 * time.Millisecond
)

// isFromOtherSite recognises requests that a page of somebody else makes in a visitor's browser.
// Browsers always say where a POST request comes from.
func isFromOtherSite(r *http.Request) bool {
	origin := r.Header.Get("Origin")
	if origin == "" {
		return false
	}
	parsed, err := url.Parse(origin)
	return err != nil || parsed.Host != r.Host
}

func (h *handler) serveQuickStart(w http.ResponseWriter, r *http.Request) {
	if isFromOtherSite(r) {
		http.Error(w, "only for our own page", http.StatusForbidden)
		return
	}
	var hello fromBrowser
	if json.NewDecoder(http.MaxBytesReader(w, r.Body, maxRequest)).Decode(&hello) != nil {
		http.Error(w, "not a hello", http.StatusBadRequest)
		return
	}
	hello.Session = "" // only for new ones
	w.Header().Set("Content-Type", "application/json")
	w.Header().Set("Cache-Control", "no-store")
	s, refusal := h.findOrStartSession(hello, clientOf(r, h.options.clientHeader))
	if refusal != "" {
		json.NewEncoder(w).Encode(toBrowser{Type: "ended", Message: refusal})
		return
	}
	output := s.firstOutput()
	answer := s.describeStart(h.options.heartbeat)
	answer.Output = output
	json.NewEncoder(w).Encode(answer)
}

func (s *session) firstOutput() []byte {
	deadline := time.After(longestQuickStart)
	var quiet <-chan time.Time // never, before there is any output
	for {
		s.mutex.Lock()
		output, ended, changed := append([]byte(nil), s.output...), s.ended, s.changed
		s.mutex.Unlock()
		if ended != nil {
			return output
		}
		if len(output) > 0 {
			quiet = time.After(quietAfterFirstOutput)
		}
		select {
		case <-changed:
		case <-quiet:
			return output
		case <-deadline:
			return output
		}
	}
}
