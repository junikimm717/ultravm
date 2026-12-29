// SPDX-License-Identifier: GPL-2.0-only
// Direct tests of rules from protocol.go that need too rare a coincidence for the simulation.

package main

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"testing"
	"time"
)

// idleVMs run until they are ended.
type idleVMs struct{}

func (idleVMs) prepare(context.Context, *swarm, string) error { return nil }

func (idleVMs) check(context.Context, *swarm) error { return nil }

func (idleVMs) execute(ctx context.Context, _ *swarm, _ attempt, _ string) (event, error) {
	<-ctx.Done()
	return event{}, ctx.Err()
}

func newIdleWorker(t *testing.T) *worker {
	start := time.Now()
	now := func() time.Duration { return time.Since(start) }
	w := newWorker(t.Context(), t.TempDir(), idleVMs{}, now)
	greet(t, w, 1)
	waitUntil(t, "the worker is ready", func() bool {
		w.mutex.Lock()
		defer w.mutex.Unlock()
		return w.ready
	})
	return w
}

func greet(t *testing.T, w *worker, epoch int64) helloReply {
	t.Helper()
	plan := &swarm{Inputs: []string{"1", "2"}}
	reply, err := w.hello(t.Context(), helloRequest{Version: protocolVersion, Epoch: epoch,
		Plan: plan, Lease: time.Minute})
	if err != nil {
		t.Fatal(err)
	}
	return reply
}

func expectRejected(t *testing.T, w *worker, request syncRequest, wanted error) {
	t.Helper()
	request.Wanted = []attempt{{1, 1}}
	if _, err := w.sync(t.Context(), request); !errors.Is(err, wanted) {
		t.Errorf("rule broken: the reply is %v instead of %v", err, wanted)
	}
	w.mutex.Lock()
	defer w.mutex.Unlock()
	if len(w.works) > 0 {
		t.Error("rule broken: a job was started")
	}
}

func TestRuleOldCoordinatorsAreIgnored(t *testing.T) {
	w := newIdleWorker(t)
	reply := greet(t, w, 2)
	expectRejected(t, w, syncRequest{Boot: reply.Boot, Epoch: 1, Sequence: 1000, Echo: reply.Now},
		errOutdated)
	if err := w.end(t.Context(), reply.Boot, 1); !errors.Is(err, errOutdated) {
		t.Errorf("rule broken: the reply to end is %v", err)
	}
	old := helloRequest{Version: protocolVersion, Epoch: 1}
	if _, err := w.hello(t.Context(), old); err == nil {
		t.Error("rule broken: an old coordinator is welcome")
	}
}

func TestRuleRequestsToAnotherBootAreIgnored(t *testing.T) {
	w := newIdleWorker(t)
	reply := greet(t, w, 1)
	expectRejected(t, w, syncRequest{Boot: "another", Epoch: 1, Sequence: 1, Echo: reply.Now},
		errOtherBoot)
}

func TestRuleNewJobsComeWithANewLease(t *testing.T) {
	s := &swarm{directory: t.TempDir(), Inputs: []string{"1"}}
	record, err := s.openRecord()
	if err != nil {
		t.Fatal(err)
	}
	m := newMachine("back again", nil)
	m.ready, m.places = true, 1
	c := &cluster{swarm: s, record: record, tries: 9, lease: time.Minute,
		machines: []*machine{m}, note: t.Logf}
	c.takeOver([]event{{Job: 1, State: waiting}}, func(jobState) bool { return true })
	m.lastEcho = time.Now().Add(-time.Hour) // there was no contact for long, but now there is
	attempts, err := c.assign(m, time.Now())
	if err != nil || len(attempts) != 1 {
		t.Fatal(attempts, err)
	}
	c.checkLeases(time.Now())
	if !c.isAssigned(m, attempts[0]) {
		t.Error("rule broken: the job is taken away while it is on its way to the machine")
	}
}

func TestRuleOnlyWhoHasTheJobDeliversItsResult(t *testing.T) {
	s := &swarm{directory: t.TempDir(), Inputs: []string{"1"}}
	record, err := s.openRecord()
	if err != nil {
		t.Fatal(err)
	}
	slow, fast := newMachine("slow", nil), newMachine("fast", nil)
	c := &cluster{swarm: s, record: record, tries: 9, machines: []*machine{slow, fast},
		note: t.Logf, persist: func() error { return nil }}
	c.takeOver([]event{{Job: 1, State: waiting}}, func(jobState) bool { return true })
	for _, m := range c.machines {
		m.ready, m.places = true, 1
		if attempts, err := c.assign(m, time.Now()); err != nil || len(attempts) != 1 {
			t.Fatal(attempts, err)
		}
		if m == slow {
			c.mutex.Lock()
			c.releaseLocked(slow, "no contact")
			c.mutex.Unlock()
		}
	}
	unpacked := filepath.Join(t.TempDir(), "job")
	if err := os.Mkdir(unpacked, 0o700); err != nil {
		t.Fatal(err)
	}
	result := event{State: succeeded}
	if err := c.commit(slow, attempt{1, 1}, result, unpacked); !errors.Is(err, errGone) {
		t.Errorf("rule broken: the late result was accepted: %v", err)
	}
	if err := c.commit(fast, attempt{1, 2}, result, unpacked); err != nil {
		t.Errorf("the good result was refused: %v", err)
	}
}
