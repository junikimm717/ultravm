// SPDX-License-Identifier: GPL-2.0-only
// This file decides what about a VM looks suspicious. It can only judge what is visible from the
// outside. So it notices heavy use, and not what somebody does.

package main

import (
	"fmt"
	"time"
)

const (
	busyPercent   = 90 // of one CPU core
	busyFor       = time.Minute
	floodPerS     = 5 << 20 // bytes of output
	floodFor      = 10 * time.Second
	memoryPercent = 80 // of what a VM can use
	startsPerMin  = 20
)

// watchedVM is what the watcher remembers about a VM.
type watchedVM struct {
	last                  event
	busySince, floodSince time.Time
	lastInput             time.Time
	outPerS               float64
	alerts                map[string]string // what is suspicious right now, by kind
}

type watcher struct {
	server   event
	vms      map[int64]*watchedVM
	starts   []time.Time
	tooMany  bool
	newAlert func(at time.Time, text string)
}

func newWatcher(newAlert func(time.Time, string)) *watcher {
	return &watcher{vms: map[int64]*watchedVM{}, newAlert: newAlert}
}

func (w *watcher) handle(e event) {
	switch e.Event {
	case "server":
		w.server = e
	case "vm_started":
		w.countStart(e.Time)
	case "vm_sample":
		w.handleSample(e)
	case "vm_ended":
		delete(w.vms, e.VM)
		if e.Reason == "crash" || e.Reason == "abuse" || e.Reason == "failure" {
			w.newAlert(e.Time, fmt.Sprintf("VM %d ended because of: %s", e.VM, e.Reason))
		}
	}
}

func (w *watcher) countStart(now time.Time) {
	recent := w.starts[:0]
	for _, start := range append(w.starts, now) {
		if now.Sub(start) < time.Minute {
			recent = append(recent, start)
		}
	}
	w.starts = recent
	tooMany := len(recent) > startsPerMin
	if tooMany && !w.tooMany {
		w.newAlert(now, fmt.Sprintf("more than %d VMs started within a minute", startsPerMin))
	}
	w.tooMany = tooMany
}

func (w *watcher) handleSample(e event) {
	vm := w.vms[e.VM]
	if vm == nil {
		vm = &watchedVM{alerts: map[string]string{}, lastInput: e.Time}
		w.vms[e.VM] = vm
	} else {
		if *e.InBytes > *vm.last.InBytes {
			vm.lastInput = e.Time
		}
		if elapsed := e.Time.Sub(vm.last.Time).Seconds(); elapsed > 0 {
			vm.outPerS = float64(*e.OutBytes-*vm.last.OutBytes) / elapsed
		}
	}
	vm.last = e

	isBusy := e.CPUPct != nil && *e.CPUPct >= busyPercent
	text := "keeps the CPU busy"
	if e.Time.Sub(vm.lastInput) >= busyFor {
		text += ", and nobody is typing"
	}
	w.set(vm, "cpu", text, lasts(&vm.busySince, isBusy, e.Time, busyFor))
	isFlood := vm.outPerS >= floodPerS
	w.set(vm, "output", "floods the terminal", lasts(&vm.floodSince, isFlood, e.Time, floodFor))
	limit := float64(w.server.LimitMiB) * memoryPercent / 100
	w.set(vm, "memory", "is close to its memory limit", limit > 0 && *e.MemoryMiB >= limit)
}

// lasts returns whether the state has been the same for long enough.
func lasts(since *time.Time, state bool, now time.Time, enough time.Duration) bool {
	if !state {
		*since = time.Time{}
		return false
	}
	if since.IsZero() {
		*since = now
	}
	return now.Sub(*since) >= enough
}

func (w *watcher) set(vm *watchedVM, kind, text string, active bool) {
	if !active {
		delete(vm.alerts, kind)
		return
	}
	if _, known := vm.alerts[kind]; !known {
		w.newAlert(vm.last.Time, fmt.Sprintf("VM %d %s", vm.last.VM, text))
	}
	vm.alerts[kind] = text
}
