// SPDX-License-Identifier: GPL-2.0-only
// Tests of the times that visitors experience.

package main

import (
	"os/exec"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
)

func TestLatencyIsMeasured(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	b := visit(t, s, nil)
	b.slowness = 150 * time.Millisecond
	b.waitFor("$")
	b.press("stty -echo; read -n1 x; sleep 0.4; echo la''te\n")
	b.waitFor("read") // the echo of the line
	time.Sleep(200 * time.Millisecond)
	b.send(websocket.MessageText, `{"type":"performance","wanted":true}`)
	b.press("k")
	b.waitFor("late")
	b.waitUntil("samples", func() bool { return len(b.samples) >= 3 })
	last := b.samples[len(b.samples)-1]
	if network := *last.NetworkMs; network < 150 || network > 400 {
		t.Errorf("an answer after 150 ms counts as %v ms through the network", network)
	}
	if vm := *last.VMMs; vm < 400 || vm > 800 {
		t.Errorf("output 400 ms after a key counts as %v ms", vm)
	}
	if last.PageMs != 50 || last.ConnectMs != 20 || last.ReadyMs != 120 || last.KeyMs != 0 {
		t.Errorf("what the browser has measured did not arrive, or was not checked: %+v", last)
	}
}

func TestNobodyLooksNobodyIsAsked(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	b := visit(t, s, nil)
	b.waitFor("$")
	b.press("sleep 2.5; echo do''ne\n")
	b.waitFor("done")
	if network := s.telemetry.vms[1].latency.network; network != 0 {
		t.Errorf("the browser was asked, and answered in %v", network)
	}
}

func TestStalledNetworkShowsAtOnce(t *testing.T) {
	t.Parallel()
	var l latency
	l.ask()
	time.Sleep(50 * time.Millisecond)
	var e event
	l.describe(&e)
	if e.NetworkMs == nil || *e.NetworkMs < 50 {
		t.Errorf("no answer for 50 ms shows as %v", e.NetworkMs)
	}
	if l.ask() {
		t.Error("asked again before there was an answer")
	}
	l.disconnected()
	l.connected()
	l.describe(&e)
	if e.IsAway || e.Reconnects != 1 || !l.ask() {
		t.Errorf("after a reconnection: %+v", e)
	}
}

// Someone who types fast presses the next key before the last one shows.
func TestTypingDelay(t *testing.T) {
	t.Parallel()
	node, err := exec.LookPath("node")
	if err != nil {
		t.Fatal("this test needs Node.js 22 or newer, to run the code of the page")
	}
	for _, intervalMs := range []string{"3", "10", "80", "150", "2000"} {
		output, err := exec.Command(node, "testdata/typist.mjs", "100", intervalMs).CombinedOutput()
		if err != nil {
			t.Fatalf("%v: %s", err, output)
		}
		if shown := strings.TrimSpace(string(output)); shown != "100" {
			t.Errorf("a key every %s ms: the page shows %s ms, not 100", intervalMs, shown)
		}
	}
}
