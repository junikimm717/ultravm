// SPDX-License-Identifier: GPL-2.0-only
// Direct tests of rules from protocol.go that need too rare a coincidence for the simulation.

package main

import (
	"context"
	"errors"
	"os"
	"path/filepath"
	"sync/atomic"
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

// slowVMs take a moment to end.
type slowVMs struct {
	idleVMs
	running atomic.Int32
}

func (v *slowVMs) execute(ctx context.Context, _ *swarm, _ attempt, _ string) (event, error) {
	v.running.Add(1)
	defer v.running.Add(-1)
	<-ctx.Done()
	time.Sleep(50 * time.Millisecond)
	return event{}, ctx.Err()
}

func newIdleWorker(t *testing.T) *worker { return newWorkerWith(t, idleVMs{}) }

func newWorkerWith(t *testing.T, e executor) *worker {
	start := time.Now()
	now := func() time.Duration { return time.Since(start) }
	w := newWorker(t.Context(), t.TempDir(), e, now)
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

// If a machine says that it cannot run VMs, others get its jobs, but only when it has ended them.
func TestRuleJobsLeaveABrokenMachineWhenNothingRunsThere(t *testing.T) {
	s := &swarm{directory: t.TempDir(), Inputs: []string{"1"}}
	record, err := s.openRecord()
	if err != nil {
		t.Fatal(err)
	}
	vms := &slowVMs{}
	w := newWorkerWith(t, vms)
	m := newMachine("broken", nil)
	m.boot, m.ready, m.places = w.boot, true, 1
	c := &cluster{swarm: s, record: record, tries: 9, lease: time.Minute, epoch: 1,
		machines: []*machine{m}, note: t.Logf}
	c.takeOver([]event{{Job: 1, State: waiting}}, func(jobState) bool { return true })
	attempts, err := c.assign(m, time.Now())
	if err != nil || len(attempts) != 1 {
		t.Fatal(attempts, err)
	}
	request := syncRequest{Boot: w.boot, Epoch: 1, Sequence: 1, Echo: w.now(), Wanted: attempts}
	if _, err := w.sync(t.Context(), request); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "the job runs", func() bool { return vms.running.Load() == 1 })
	m.problem = "cannot start a VM"
	c.endWorker(t.Context(), m, w)
	if vms.running.Load() != 0 {
		t.Error("rule broken: others get the job while it still runs")
	}
	if c.isAssigned(m, attempts[0]) {
		t.Error("the job stays with a machine that will never do it")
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
			c.releaseLocked(slow, slow.attemptsLocked(), "no contact")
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

// The record can have jobs from before and after a crash of the same worker. Only the first ones
// are certainly not running any more.
func TestRuleOnlyJobsFromBeforeTheCrashAreFree(t *testing.T) {
	s := &swarm{directory: t.TempDir(), Inputs: []string{"1", "2", "3"}}
	m := newMachine("crashed once", nil)
	c := &cluster{swarm: s, tries: 9, lease: time.Minute, machines: []*machine{m}, note: t.Logf}
	c.takeOver([]event{
		{Job: 1, State: running, Machine: m.name, Boot: "before", Attempt: 1},
		{Job: 2, State: running, Machine: m.name, Boot: "after", Attempt: 1},
		{Job: 3, State: running, Machine: m.name, Boot: "before", Attempt: 1},
	}, func(jobState) bool { return true })
	(&session{cluster: c, machine: m}).meet(helloReply{Boot: "after", Processor: 1})
	if !c.isAssigned(m, attempt{2, 1}) {
		t.Error("rule broken: others get a job that is still running")
	}
	if c.isAssigned(m, attempt{1, 1}) || c.isAssigned(m, attempt{3, 1}) {
		t.Error("jobs from before the crash are not given out again")
	}
}
