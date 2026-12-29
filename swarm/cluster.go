// SPDX-License-Identifier: GPL-2.0-only
// The coordinator: which job is on which machine, and what has come out. See protocol.go.
//
// A cluster only decides. machine.go talks to the workers.

package main

import (
	"errors"
	"fmt"
	"os"
	"sort"
	"sync"
	"time"
)

const (
	defaultLease = 30 * time.Second
	defaultTries = 5
	// If jobs are shorter than this, a machine gets more than it can run, so that it does not have
	// to wait for us between two of them.
	shortJob = time.Second
)

type progress struct {
	number  int      // of the last attempt
	machine *machine // that has it now
	isOver  bool
	losses  int // attempts without a result
}

type cluster struct {
	swarm    *swarm
	record   *recorder
	epoch    int64
	lease    time.Duration
	tries    int
	giveUp   time.Duration // after this time without any machine
	input    inputArchive
	machines []*machine
	note     func(format string, arguments ...any) // for people
	unpack   func(archive, directory string) error
	persist  func() error // all files with results so far

	mutex       sync.Mutex
	jobs        map[job]*progress
	waiting     []job
	left        int     // jobs that are not over
	finished    []event // are not in the record yet, see writeResults
	sequence    int64
	lastContact time.Time
	change      chan struct{} // closed and replaced when machines may get something else to do
	failure     error         // why we cannot go on
}

// reserve is how much longer than the lease we wait before others get the jobs. The clocks may run
// at slightly different speeds, and it takes a moment to end a VM.
func (c *cluster) reserve() time.Duration { return c.lease/10 + time.Second }

func (c *cluster) announceLocked() {
	close(c.change)
	c.change = make(chan struct{})
}

func (c *cluster) stopLocked(err error) {
	if c.failure == nil {
		c.failure = err
	}
	c.announceLocked()
}

// isOver returns a channel that is closed at the next change if there is more to do.
func (c *cluster) isOver() (bool, chan struct{}) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	return c.left == 0 || c.failure != nil, c.change
}

// takeOver continues where the record ends. Whatever was running may still be: the machines do not
// know yet that there is a new coordinator.
func (c *cluster) takeOver(events []event, isWanted func(jobState) bool) {
	c.jobs = map[job]*progress{}
	c.change = make(chan struct{})
	now := time.Now()
	c.lastContact = now
	for _, e := range events {
		p := &progress{number: e.Attempt, isOver: !isWanted(e.State)}
		c.jobs[e.Job] = p
		if p.isOver {
			continue
		}
		c.left++
		if e.State != running || e.Machine == "" {
			c.waiting = append(c.waiting, e.Job)
			continue
		}
		m := c.machineNamed(e.Machine)
		m.assigned[attempt{e.Job, e.Attempt}] = e.Boot
		m.boot, m.lastEcho = e.Boot, now
		p.machine = m
	}
}

// machineNamed also finds those that we no longer use. We only wait for their leases to end.
func (c *cluster) machineNamed(name string) *machine {
	for _, m := range c.machines {
		if m.name == name {
			return m
		}
	}
	m := newMachine(name, nil)
	c.machines = append(c.machines, m)
	return m
}

// assign fills up a machine with jobs, and returns all that it should have. The next request tells
// it, with a lease that counts from echoTime at the latest. This has to be noted together with the
// jobs: with the old lease, checkLeases would take them away while the request is on its way. And
// the machine may have the new one from now on, whatever we hear or do not hear from it.
func (c *cluster) assign(m *machine, echoTime time.Time) ([]attempt, error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	m.lastEcho = echoTime
	var started []event
	for m.canTakeMoreLocked() && len(c.waiting) > 0 && c.failure == nil {
		j := c.waiting[0]
		c.waiting = c.waiting[1:]
		p := c.jobs[j]
		p.number++
		p.machine = m
		m.assigned[attempt{j, p.number}] = m.boot
		started = append(started, event{Job: j, Input: c.swarm.input(j), State: running,
			Machine: m.name, Boot: m.boot, Attempt: p.number})
	}
	// Before the machine hears of it. Otherwise, after a crash, we would not know where to look.
	if err := c.record.addDurably(started); err != nil {
		c.stopLocked(err)
		return nil, err
	}
	return m.attemptsLocked(), nil
}

// releaseLocked takes jobs from a machine on which they certainly do not run any more.
func (c *cluster) releaseLocked(m *machine, attempts []attempt, reason string) {
	for i := len(attempts) - 1; i >= 0; i-- { // the first one shall be the first again
		a := attempts[i]
		delete(m.assigned, a)
		c.tryAgainLocked(a, event{State: couldNotRun, Machine: m.name,
			Reason: fmt.Sprintf("%s; tried %d times", reason, c.jobs[a.Job].losses+1)})
	}
	if len(attempts) > 0 {
		c.note("%s: %s. Its %d jobs run again", m.name, reason, len(attempts))
		c.announceLocked()
	}
}

// tryAgainLocked is for attempts without a result. After too many of them, the job is over.
func (c *cluster) tryAgainLocked(a attempt, result event) {
	p := c.jobs[a.Job]
	p.machine = nil
	p.losses++
	if p.losses < c.tries {
		c.waiting = append([]job{a.Job}, c.waiting...)
		c.announceLocked()
		return
	}
	result.Job, result.Input, result.Attempt = a.Job, c.swarm.input(a.Job), a.Number
	c.finishLocked(result)
}

func (c *cluster) finishLocked(result event) {
	c.jobs[result.Job].machine = nil
	c.finished = append(c.finished, result)
	c.announceLocked()
}

// writeResults records what has finished. If the record says that a job is over, its files must be
// there, even after a power failure. Waiting for the disk takes time, so this is for many at once.
func (c *cluster) writeResults() error {
	c.mutex.Lock()
	finished := c.finished
	c.finished = nil
	c.mutex.Unlock()
	if len(finished) == 0 {
		return nil
	}
	if err := c.persist(); err != nil {
		return err
	}
	if err := c.record.addDurably(finished); err != nil {
		return err
	}
	c.mutex.Lock()
	defer c.mutex.Unlock()
	for _, result := range finished {
		c.jobs[result.Job].isOver = true
		c.left--
	}
	c.announceLocked()
	return nil
}

func (c *cluster) isAssigned(m *machine, a attempt) bool {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	return m.hasLocked(a)
}

// commit makes the result of an attempt that of the job. `unpacked` is a directory with its files.
func (c *cluster) commit(m *machine, a attempt, result event, unpacked string) error {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	if !m.hasLocked(a) {
		return errGone // too late: somebody else has the job now
	}
	result.Job, result.Input, result.Machine = a.Job, c.swarm.input(a.Job), m.name
	result.Attempt, result.Boot = a.Number, ""
	delete(m.assigned, a)
	if result.State == couldNotRun {
		if c.jobs[a.Job].losses+1 < c.tries {
			c.tryAgainLocked(a, result)
			return nil
		}
	} else {
		m.lastDuration = time.Duration(result.Seconds * float64(time.Second))
	}
	target := c.swarm.jobDirectory(a.Job)
	if err := os.RemoveAll(target); err != nil { // of an earlier try, before a resume
		return err
	}
	if err := os.Rename(unpacked, target); err != nil {
		return err
	}
	c.finishLocked(result)
	return nil
}

func (c *cluster) stop(err error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	c.stopLocked(err)
}

// checkForAnyMachineLocked ends the swarm if no machine can ever do something again.
func (c *cluster) checkForAnyMachineLocked() {
	var problems []string
	for _, m := range c.machines {
		if m.connect == nil {
			continue
		}
		if m.problem == "" {
			return
		}
		problems = append(problems, m.name+": "+m.problem)
	}
	sort.Strings(problems)
	c.stopLocked(fmt.Errorf("no machine can run jobs: %q", problems))
}

// checkLeases releases the jobs of machines that we have not reached for too long.
func (c *cluster) checkLeases(now time.Time) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	for _, m := range c.machines {
		if len(m.assigned) > 0 && now.After(m.lastEcho.Add(c.lease+c.reserve())) {
			c.releaseLocked(m, m.attemptsLocked(), "no contact")
		}
	}
	if c.giveUp > 0 && now.After(c.lastContact.Add(c.giveUp)) {
		c.stopLocked(errors.New("no contact with any machine for " + c.giveUp.String()))
	}
}
