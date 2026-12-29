// SPDX-License-Identifier: GPL-2.0-only
// This file answers HTTP requests, above all for the connection to a terminal.

package main

import (
	"context"
	"io"
	"log"
	"net/http"
	"sync"
	"sync/atomic"
	"time"

	"github.com/coder/websocket"
)

// The page may only load its own files, talk to this server, and not be shown inside of others.
// xterm.js creates style elements, hence unsafe-inline.
const contentPolicy = "default-src 'none'; script-src 'self'; style-src 'self' 'unsafe-inline'; " +
	"connect-src 'self'; img-src 'self' data:; base-uri 'none'; form-action 'self'; " +
	"frame-src 'self'; frame-ancestors 'none'"

const maxTokenLength = 100

type handler struct {
	ctx          context.Context // ends when the server does
	installation installation
	options      options
	guests       *guests
	telemetry    *telemetry
	sessions     sync.Map // from tokens to *session
	sessionCount atomic.Int64
	connections  sync.WaitGroup
	mux          http.ServeMux
	proxyWarning sync.Once
}

func newHandler(ctx context.Context, i installation, o options, t *telemetry) *handler {
	h := &handler{
		ctx: ctx, installation: i, options: o, guests: newGuests(o.limits), telemetry: t,
	}
	h.mux.HandleFunc("GET /{$}", servePage)
	h.mux.HandleFunc("GET /"+assetPrefix+"{version}/{path...}", serveAsset)
	h.mux.HandleFunc("GET /terminal", h.serveTerminal)
	h.mux.HandleFunc("POST /session", h.serveQuickStart)
	h.mux.HandleFunc("POST /leave", h.serveLeave)
	h.mux.HandleFunc("GET /files/list", h.forSession(h.serveListing))
	h.mux.HandleFunc("POST /files/download", h.forSession(h.serveDownload))
	h.mux.HandleFunc("POST /files/upload", h.forSession(h.serveUpload))
	return h
}

func (h *handler) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	w.Header().Set("Content-Security-Policy", contentPolicy)
	w.Header().Set("X-Content-Type-Options", "nosniff")
	// With "no-referrer", browsers would not say that our own form comes from us
	w.Header().Set("Referrer-Policy", "same-origin")
	h.mux.ServeHTTP(w, r)
}

func (h *handler) serveTerminal(w http.ResponseWriter, r *http.Request) {
	if h.options.clientHeader == "" && r.Header.Get("CF-Connecting-IP") != "" {
		h.proxyWarning.Do(func() {
			log.Print("this runs behind Cloudflare, so all visitors count as one. " +
				"Use -client-header CF-Connecting-IP to tell them apart")
		})
	}
	// Refuses pages of other origins
	socket, err := websocket.Accept(w, r, nil)
	if err != nil {
		return // the library has answered
	}
	defer socket.CloseNow()
	h.connections.Add(1)
	defer h.connections.Done()
	h.serveConnection(socket, clientOf(r, h.options.clientHeader))
}

// serveLeave ends a session whose page is being closed. The body is its token. Browsers often lose
// what a page sends through a WebSocket at that moment, but not requests made for this purpose.
func (h *handler) serveLeave(w http.ResponseWriter, r *http.Request) {
	token, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxTokenLength))
	if err != nil {
		http.Error(w, "not a session", http.StatusBadRequest)
		return
	}
	if known, ok := h.sessions.Load(string(token)); ok {
		known.(*session).stop(endedByVisitor)
	}
	w.WriteHeader(http.StatusNoContent)
}

// waitForGoodbyes gives visitors the time to learn that the server ends.
func (h *handler) waitForGoodbyes(limit time.Duration) {
	done := make(chan struct{})
	go func() {
		h.connections.Wait()
		close(done)
	}()
	select {
	case <-done:
	case <-time.After(limit):
	}
}
