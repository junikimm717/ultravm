// SPDX-License-Identifier: GPL-2.0-only
// The coordinator's side of one worker: keeps in touch with it, and fetches results.

package main

import (
	"context"
	"errors"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"path/filepath"
	"slices"
	"sort"
	"sync"
	"time"
)

const (
	requestTimeout   = 20 * time.Second // for those that do not wait for anything
	firstPause       = 200 * time.Millisecond
	longestPause     = 5 * time.Second
	fetchesAtOnce    = 8
	maxBadDownloads  = 3
	leaseCheckPeriod = 100 * time.Millisecond
	writePeriod      = 20 * time.Millisecond
	endTimeout       = 3 * time.Second
)

type machine struct {
	name    string
	connect func() workerAPI // nil if we only wait for its lease to end
	// What ssh has said, which explains why there is no contact
	complaints lastWords

	// The rest belongs to the mutex of the cluster
	assigned     map[attempt]string // to which boot. After a crash, there may be several
	boot         string
	places       int
	ready        bool
	problem      string    // why it gets no jobs
	lastEcho     time.Time // when we got what we last repeated. Its lease counts from before that
	lastDuration time.Duration
	isReachable  bool
	wasTried     bool
}

func newMachine(name string, connect func() workerAPI) *machine {
	return &machine{name: name, connect: connect, assigned: map[attempt]string{},
		lastDuration: shortJob}
}

func (m *machine) canTakeMoreLocked() bool {
	limit := m.places
	if m.lastDuration < shortJob {
		limit *= 3
	}
	return m.ready && m.problem == "" && len(m.assigned) < limit
}

func (m *machine) hasLocked(a attempt) bool {
	_, ok := m.assigned[a]
	return ok
}

func (m *machine) attemptsLocked() []attempt {
	attempts := make([]attempt, 0, len(m.assigned))
	for a := range m.assigned {
		attempts = append(attempts, a)
	}
	sort.Slice(attempts, func(i, k int) bool { return attempts[i].Job < attempts[k].Job })
	return attempts
}

// session is the contact with one boot of a worker.
type session struct {
	*cluster
	machine  *machine
	api      workerAPI
	boot     string
	echo     time.Duration
	echoTime time.Time // when we got it
	ready    bool
	known    map[attempt]bool // are done, and being fetched
	fetches  chan struct{}
	fetchers sync.WaitGroup
}

// serve keeps a machine busy until the swarm is over.
func (c *cluster) serve(ctx context.Context, m *machine) {
	api := m.connect()
	pause := firstPause
	for ctx.Err() == nil {
		if over, _ := c.isOver(); over {
			break
		}
		contact, err := c.talk(ctx, m, api)
		if errors.Is(err, errRefused) {
			c.exclude(m, err)
			break
		}
		if ctx.Err() == nil && err != nil {
			c.loseContact(m, err)
		}
		if contact {
			pause = firstPause
		}
		select { // not all at the same moment
		case <-time.After(pause/2 + rand.N(pause/2)):
		case <-ctx.Done():
		}
		pause = min(2*pause, longestPause)
	}
	c.endWorker(ctx, m, api)
}

func (c *cluster) endWorker(ctx context.Context, m *machine, api workerAPI) {
	c.mutex.Lock()
	boot := m.boot
	c.mutex.Unlock()
	ending, cancel := context.WithTimeout(context.WithoutCancel(ctx), endTimeout)
	defer cancel()
	if api.end(ending, boot, c.epoch) != nil {
		return // it stops by itself when its lease ends
	}
	c.mutex.Lock()
	defer c.mutex.Unlock()
	if m.problem != "" { // others can have its jobs right away
		c.releaseLocked(m, m.attemptsLocked(), "gets no more jobs")
	}
}

func (c *cluster) exclude(m *machine, err error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	if m.problem == "" {
		m.problem = err.Error()
		c.note("%s: %s", m.name, m.problem)
	}
	c.checkForAnyMachineLocked()
}

func (c *cluster) loseContact(m *machine, err error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	if m.isReachable || !m.wasTried {
		reason := err.Error()
		if words := m.complaints.String(); words != "" {
			reason = words
		}
		c.note("%s: no contact, trying again (%s)", m.name, reason)
	}
	m.isReachable, m.wasTried = false, true
}

func (c *cluster) haveContact(m *machine) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	if m.wasTried && !m.isReachable {
		c.note("%s: contact", m.name)
	}
	m.isReachable, m.wasTried = true, true
	c.lastContact = time.Now()
}

// talk returns when something goes wrong. The caller then starts from the beginning.
func (c *cluster) talk(ctx context.Context, m *machine, api workerAPI) (contact bool, err error) {
	ctx, cancel := context.WithCancel(ctx)
	s := &session{cluster: c, machine: m, api: api, known: map[attempt]bool{},
		fetches: make(chan struct{}, fetchesAtOnce)}
	defer s.fetchers.Wait()
	defer cancel()
	if err := s.introduce(ctx); err != nil {
		return false, err
	}
	for ctx.Err() == nil {
		over, change := c.isOver()
		if over {
			return true, nil
		}
		if err := s.syncOnce(ctx, change); err != nil {
			return true, err
		}
	}
	return true, ctx.Err()
}

func (s *session) introduce(ctx context.Context) error {
	request := helloRequest{Version: protocolVersion, Epoch: s.epoch, Plan: s.swarm,
		Lease: s.lease, InputSize: s.input.size, InputSHA256: s.input.sha256}
	for {
		limited, cancel := context.WithTimeout(ctx, requestTimeout)
		reply, err := s.api.hello(limited, request)
		cancel()
		if errors.Is(err, errOutdated) {
			s.stop(errors.New("another ultravm has taken over this swarm"))
		}
		if err != nil {
			return err
		}
		s.meet(reply)
		if reply.HasInput >= s.input.size {
			return nil
		}
		data, err := s.input.read(reply.HasInput)
		if err != nil {
			s.stop(err)
			return err
		}
		limited, cancel = context.WithTimeout(ctx, requestTimeout)
		err = s.api.putInput(limited, reply.Boot, reply.HasInput, data)
		cancel()
		if err != nil {
			return err
		}
	}
}

func (s *session) meet(reply helloReply) {
	s.haveContact(s.machine)
	s.mutex.Lock()
	defer s.mutex.Unlock()
	m := s.machine
	fromOtherBoots := slices.DeleteFunc(m.attemptsLocked(), func(a attempt) bool {
		return m.assigned[a] == reply.Boot
	})
	s.releaseLocked(m, fromOtherBoots, "the worker was started again")
	if m.boot != reply.Boot {
		m.boot, m.ready = reply.Boot, false
	}
	m.places = reply.Processor
	s.boot, s.echo, s.echoTime = reply.Boot, reply.Now, time.Now()
}

func (s *session) syncOnce(ctx context.Context, change chan struct{}) error {
	wanted, err := s.assign(s.machine, s.echoTime)
	if err != nil {
		return err
	}
	wait := s.lease / 6
	request := syncRequest{Boot: s.boot, Epoch: s.epoch, Sequence: s.nextSequence(), Echo: s.echo,
		Wanted: wanted, Wait: wait, KnownReady: s.ready}
	s.mutex.Lock()
	for a := range s.known {
		request.KnownDone = append(request.KnownDone, a)
	}
	s.mutex.Unlock()

	// A change that concerns this machine makes the waiting pointless
	limited, cancel := context.WithTimeout(ctx, wait+s.lease/3)
	defer cancel()
	interrupted := make(chan struct{})
	go func() {
		for {
			select {
			case <-change:
			case <-limited.Done():
				return
			}
			if s.hasOtherWishes(wanted) {
				close(interrupted)
				cancel()
				return
			}
			_, change = s.isOver()
		}
	}()
	reply, err := s.api.sync(limited, request)
	if err != nil {
		select {
		case <-interrupted:
			return nil // the worker may or may not have it, and gets a newer one now
		default:
			return err
		}
	}
	s.haveContact(s.machine)
	s.echo, s.echoTime = reply.Now, time.Now()
	return s.handle(ctx, reply)
}

// nextSequence is unique within an epoch, also over several sessions.
func (s *session) nextSequence() int64 {
	s.mutex.Lock()
	defer s.mutex.Unlock()
	s.cluster.sequence++
	return s.cluster.sequence
}

func (s *session) hasOtherWishes(wanted []attempt) bool {
	if over, _ := s.isOver(); over {
		return true
	}
	s.mutex.Lock()
	defer s.mutex.Unlock()
	return !slices.Equal(wanted, s.machine.attemptsLocked()) ||
		(s.machine.canTakeMoreLocked() && len(s.waiting) > 0)
}

func (s *session) handle(ctx context.Context, reply syncReply) error {
	if reply.Problem != "" {
		return fmt.Errorf("%w: %s", errRefused, reply.Problem)
	}
	s.mutex.Lock()
	if reply.Ready && !s.machine.ready {
		s.machine.ready = true
	}
	s.ready = reply.Ready
	var toFetch []attemptStatus
	for _, status := range reply.Attempts {
		if status.Done && s.machine.hasLocked(status.attempt) && !s.known[status.attempt] {
			s.known[status.attempt] = true
			toFetch = append(toFetch, status)
		}
	}
	s.mutex.Unlock()
	for _, status := range toFetch {
		s.fetchers.Add(1)
		go func() {
			defer s.fetchers.Done()
			s.fetch(ctx, status)
		}()
	}
	return nil
}

// fetch gets the result of an attempt and commits it. If this does not work, the attempt is still
// assigned, so the next session tries again.
func (s *session) fetch(ctx context.Context, status attemptStatus) {
	select {
	case s.fetches <- struct{}{}:
		defer func() { <-s.fetches }()
	case <-ctx.Done():
		return
	}
	defer func() {
		s.mutex.Lock()
		delete(s.known, status.attempt)
		s.announceLocked()
		s.mutex.Unlock()
	}()
	err := errDamaged
	for try := 0; try < maxBadDownloads && errors.Is(err, errDamaged); try++ {
		err = s.fetchOnce(ctx, status)
	}
	if errors.Is(err, errDamaged) {
		status.Result = event{State: couldNotRun, Reason: "its results arrived damaged"}
		status.Size = 0
		err = s.fetchOnce(ctx, status)
	}
	if err == nil || errors.Is(err, errGone) || errors.Is(err, errOtherBoot) || ctx.Err() != nil {
		return
	}
	var ours *localError
	if errors.As(err, &ours) { // for example because our disk is full
		s.stop(err)
	}
}

var errDamaged = errors.New("damaged")

// localError is a problem of this computer, and not of the connection or the other one.
type localError struct{ error }

func (s *session) fetchOnce(ctx context.Context, status attemptStatus) error {
	directory, err := os.MkdirTemp(s.swarm.directory, incomingPrefix)
	if err != nil {
		return &localError{err}
	}
	defer os.RemoveAll(directory)
	unpacked := filepath.Join(directory, "job")
	if err := os.Mkdir(unpacked, 0o700); err != nil {
		return &localError{err}
	}
	if status.Size > 0 {
		archive := filepath.Join(directory, "archive")
		if err := s.download(ctx, status, archive); err != nil {
			return err
		}
		if err := s.unpack(archive, unpacked); err != nil {
			return &localError{err}
		}
	}
	err = s.commit(s.machine, status.attempt, status.Result, unpacked)
	if err != nil && !errors.Is(err, errGone) {
		return &localError{err}
	}
	return err
}

func (s *session) download(ctx context.Context, status attemptStatus, path string) error {
	file, err := os.Create(path)
	if err != nil {
		return &localError{err}
	}
	defer file.Close()
	for offset := int64(0); offset < status.Size; {
		if !s.isAssigned(s.machine, status.attempt) {
			return errGone
		}
		limited, cancel := context.WithTimeout(ctx, requestTimeout)
		data, err := s.api.readResult(limited, s.boot, status.attempt, offset)
		cancel()
		if err == nil && len(data) == 0 {
			err = io.ErrUnexpectedEOF
		}
		if errors.Is(err, errGone) || errors.Is(err, errOtherBoot) || ctx.Err() != nil {
			return err
		}
		if err != nil { // the connection comes back, or our caller ends this
			select {
			case <-time.After(firstPause):
				continue
			case <-ctx.Done():
				return ctx.Err()
			}
		}
		if _, err := file.Write(data); err != nil {
			return &localError{err}
		}
		offset += int64(len(data))
	}
	if sum, err := sha256Of(path); err != nil || sum != status.SHA256 {
		return errDamaged
	}
	return nil
}

// repeat calls f until ctx ends, and once more after that.
func repeat(ctx context.Context, period time.Duration, f func()) {
	for ctx.Err() == nil {
		f()
		select {
		case <-time.After(period):
		case <-ctx.Done():
		}
	}
	f()
}

// run returns when all jobs are over, ctx ends, or it is hopeless.
func (c *cluster) run(ctx context.Context) error {
	helping, stop := context.WithCancel(context.Background())
	var talks, helpers sync.WaitGroup
	helpers.Add(2)
	go func() {
		defer helpers.Done()
		repeat(helping, leaseCheckPeriod, func() { c.checkLeases(time.Now()) })
	}()
	go func() {
		defer helpers.Done()
		repeat(helping, writePeriod, func() {
			if err := c.writeResults(); err != nil {
				c.stop(err)
			}
		})
	}()
	for _, m := range c.machines {
		if m.connect == nil {
			continue
		}
		talks.Add(1)
		go func() {
			defer talks.Done()
			c.serve(ctx, m)
		}()
	}
	talks.Wait()
	stop()
	helpers.Wait()
	c.mutex.Lock()
	defer c.mutex.Unlock()
	return c.failure
}
