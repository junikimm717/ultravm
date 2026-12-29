// SPDX-License-Identifier: GPL-2.0-only
// How fast a VM feels to its visitor: how long it took until it was usable, and how long a key
// press takes to show.
//
// While somebody looks, the browser is asked once per second. How long its answer takes is the time
// through the network and back. The answer has what only the browser can measure. That is a claim:
// a visitor can send any number, and only fools us about their own VM.

package main

import (
	"sync"
	"time"
)

// Longer than any real value, so that nonsense does not ruin the display
const longestTiming = 10 * time.Minute

// browserTiming is what the browser measures, in milliseconds. Zero means not known (yet).
type browserTiming struct {
	// All from opening the page, or from asking for another VM. Page and connection load at the
	// same time, so these do not add up.
	RequestMs  float64 // until the browser asked for the page. These two not for another VM
	DocumentMs float64 // until the page itself has arrived
	PageMs     float64 // until its code has loaded and the terminal shows
	OpenMs     float64 // until the new connection was open
	ConnectMs  float64 // until the server has answered on the new connection
	ReadyMs    float64 // until there is a prompt

	// How long Cloudflare waited for the page from us, if it is in between. A duration.
	OriginMs float64

	KeyMs float64 // from a key press until it shows; median of the last ones
}

type latency struct {
	mutex      sync.Mutex
	browser    browserTiming
	network    time.Duration
	askedAt    time.Time // zero if the browser does not owe us an answer
	keyAt      time.Time // zero if we do not wait for the VM to show a key
	vm         time.Duration
	isAway     bool // the connection is broken
	reconnects int
}

func (l *latency) connected() {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	if l.isAway {
		l.reconnects++
	}
	l.isAway, l.askedAt = false, time.Time{}
}

func (l *latency) disconnected() {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	l.isAway, l.askedAt = true, time.Time{}
}

// ask returns whether to ask the browser now. Not if it still has to answer the last time.
func (l *latency) ask() bool {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	if !l.askedAt.IsZero() {
		return false
	}
	l.askedAt = time.Now()
	return true
}

func (l *latency) answered(timing browserTiming) {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	if l.askedAt.IsZero() {
		return
	}
	l.network, l.askedAt = time.Since(l.askedAt), time.Time{}
	for _, value := range []*float64{
		&timing.RequestMs, &timing.OriginMs, &timing.DocumentMs, &timing.PageMs,
		&timing.OpenMs, &timing.ConnectMs, &timing.ReadyMs, &timing.KeyMs,
	} {
		*value = min(max(*value, 0), float64(longestTiming.Milliseconds()))
	}
	l.browser = timing
}

// typed starts the clock for the VM, if programs usually show such a key at once: not for Enter,
// which can start something that takes long, and not for pasted text.
func (l *latency) typed(data []byte) {
	if len(data) != 1 || data[0] < ' ' || data[0] > '~' {
		return
	}
	l.mutex.Lock()
	defer l.mutex.Unlock()
	if l.keyAt.IsZero() {
		l.keyAt = time.Now()
	}
}

func (l *latency) printed() {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	if !l.keyAt.IsZero() {
		l.vm, l.keyAt = time.Since(l.keyAt), time.Time{}
	}
}

func milliseconds(d time.Duration) *float64 {
	if d == 0 {
		return nil
	}
	return rounded(float64(d.Microseconds()) / 1000)
}

func (l *latency) describe(e *event) {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	network := l.network
	if !l.askedAt.IsZero() {
		network = max(network, time.Since(l.askedAt)) // it is at least that slow by now
	}
	e.RequestMs, e.OriginMs = l.browser.RequestMs, l.browser.OriginMs
	e.DocumentMs, e.OpenMs = l.browser.DocumentMs, l.browser.OpenMs
	e.PageMs, e.ConnectMs = l.browser.PageMs, l.browser.ConnectMs
	e.ReadyMs, e.KeyMs = l.browser.ReadyMs, l.browser.KeyMs
	e.NetworkMs, e.VMMs = milliseconds(network), milliseconds(l.vm)
	e.IsAway, e.Reconnects = l.isAway, l.reconnects
}
