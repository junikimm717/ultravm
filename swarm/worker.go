// SPDX-License-Identifier: GPL-2.0-only
// A worker runs jobs on its machine for a coordinator somewhere else. See protocol.go.

package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"runtime"
	"slices"
	"sync"
	"time"
)

const (
	watchInterval = 50 * time.Millisecond
	machineChecks = 3 // before we say that this machine cannot run VMs
	checkPause    = time.Second
)

// executor is what a worker does with jobs. Tests have another one that needs no VMs.
type executor interface {
	// prepare gets the image and the unpacked input ready.
	prepare(ctx context.Context, plan *swarm, input string) error
	// execute runs a job until it ends or ctx does. When it returns, nothing of it is running. It
	// packs the results into the file archive.
	execute(ctx context.Context, plan *swarm, a attempt, archive string) (event, error)
	// check says whether this machine can run VMs. If one has failed, was it the job or us?
	check(ctx context.Context, plan *swarm) error
}

// work is an attempt on this machine.
type work struct {
	cancel context.CancelFunc
	status attemptStatus
}

type worker struct {
	directory string
	boot      string
	now       func() time.Duration // has to go on while the machine sleeps
	executor  executor
	finish    context.CancelFunc // of ctx
	// Ends us if there are still jobs after this time. 0: there are none
	tightenLeash func(end time.Duration) error
	ctx          context.Context

	mutex     sync.Mutex
	news      chan struct{} // closed and replaced when something has changed
	plan      *swarm
	lease     time.Duration
	leaseEnd  time.Duration
	epoch     int64
	sequence  int64
	wanted    []attempt
	works     map[attempt]*work
	places    chan struct{} // as many as jobs may run
	inputSize int64
	inputSHA  string
	preparing bool
	ready     bool
	problem   string
}

func newWorker(ctx context.Context, directory string, e executor,
	now func() time.Duration) *worker {
	name := make([]byte, 16)
	rand.Read(name)
	w := &worker{
		directory: directory, boot: hex.EncodeToString(name), now: now, executor: e,
		news: make(chan struct{}), works: map[attempt]*work{},
		tightenLeash: func(time.Duration) error { return nil },
		leaseEnd:     now(), // it has none yet, but is not abandoned either
	}
	w.ctx, w.finish = context.WithCancel(ctx)
	go w.watchLease()
	return w
}

func (w *worker) inputPath() string { return filepath.Join(w.directory, "input.tar") }

func (w *worker) archivePath(a attempt) string {
	return filepath.Join(w.directory, fmt.Sprintf("%d-%d.tar", a.Job, a.Number))
}

func (w *worker) announceLocked() {
	close(w.news)
	w.news = make(chan struct{})
}

func (w *worker) hello(_ context.Context, request helloRequest) (helloReply, error) {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	if request.Version != protocolVersion {
		return helloReply{}, fmt.Errorf("%w: it has another version of ultravm", errRefused)
	}
	if request.Epoch < w.epoch {
		return helloReply{}, errOutdated
	}
	if request.Epoch > w.epoch {
		w.epoch, w.sequence = request.Epoch, 0
	}
	if w.plan == nil {
		w.plan, w.lease = request.Plan, request.Lease
		w.inputSize, w.inputSHA = request.InputSize, request.InputSHA256
		places := w.plan.AtOnce
		if places < 1 {
			places = runtime.NumCPU()
		}
		w.places = make(chan struct{}, places)
	}
	size, err := w.receivedInput()
	if err != nil {
		return helloReply{}, err
	}
	w.prepareLocked(size)
	return helloReply{w.boot, w.now(), size, cap(w.places)}, nil
}

func (w *worker) receivedInput() (int64, error) {
	info, err := os.Stat(w.inputPath())
	if errors.Is(err, os.ErrNotExist) {
		return 0, nil
	}
	if err != nil {
		return 0, err
	}
	return info.Size(), nil
}

func (w *worker) putInput(_ context.Context, boot string, offset int64, data []byte) error {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	if boot != w.boot {
		return errOtherBoot
	}
	size, err := w.receivedInput()
	if err != nil || size != offset || w.preparing || size+int64(len(data)) > w.inputSize {
		return err
	}
	file, err := os.OpenFile(w.inputPath(), os.O_WRONLY|os.O_CREATE|os.O_APPEND, 0o600)
	if err != nil {
		return err
	}
	_, err = file.Write(data)
	if err = errors.Join(err, file.Close()); err != nil {
		os.Truncate(w.inputPath(), offset) // such as after half of it on a full disk
		return err
	}
	w.prepareLocked(size + int64(len(data)))
	return nil
}

// prepareLocked begins once everything is there.
func (w *worker) prepareLocked(received int64) {
	if w.preparing || received != w.inputSize {
		return
	}
	w.preparing = true
	plan, input, wantedSHA := w.plan, "", w.inputSHA
	if w.inputSize > 0 {
		input = w.inputPath()
	}
	go func() {
		var err error
		if input != "" {
			var sum string
			if sum, err = sha256Of(input); err == nil && sum != wantedSHA {
				err = errors.New("the input was damaged on its way")
			}
		}
		if err == nil {
			err = w.executor.prepare(w.ctx, plan, input)
		}
		w.mutex.Lock()
		defer w.mutex.Unlock()
		w.ready = err == nil
		if err != nil {
			w.problem = err.Error()
		}
		w.reconcileLocked()
		w.announceLocked()
	}()
}

func (w *worker) sync(ctx context.Context, request syncRequest) (syncReply, error) {
	news, err := w.accept(request)
	if err != nil {
		return syncReply{}, err
	}
	if news != nil {
		select {
		case <-news:
		case <-time.After(request.Wait):
		case <-ctx.Done():
			return syncReply{}, ctx.Err()
		}
	}
	w.mutex.Lock()
	defer w.mutex.Unlock()
	reply := syncReply{Now: w.now(), Ready: w.ready, Problem: w.problem}
	for _, work := range w.works {
		reply.Attempts = append(reply.Attempts, work.status)
	}
	return reply, nil
}

// accept returns nil if there is something to report right away.
func (w *worker) accept(request syncRequest) (news chan struct{}, err error) {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	if request.Boot != w.boot {
		return nil, errOtherBoot
	}
	isNewer := request.Epoch == w.epoch && request.Sequence > w.sequence
	leaseEnd := request.Echo + w.lease
	if !isNewer || leaseEnd <= w.now() {
		return nil, errOutdated
	}
	w.sequence, w.wanted = request.Sequence, request.Wanted
	w.leaseEnd = max(w.leaseEnd, leaseEnd)
	w.reconcileLocked()
	if (w.ready || w.problem != "") && !request.KnownReady {
		return nil, nil
	}
	for a, work := range w.works {
		if work.status.Done && !slices.Contains(request.KnownDone, a) {
			return nil, nil
		}
	}
	return w.news, nil
}

// reconcileLocked starts and ends jobs so that they are what the coordinator wants.
func (w *worker) reconcileLocked() {
	for a, work := range w.works {
		if slices.Contains(w.wanted, a) {
			continue
		}
		if work.status.Done {
			delete(w.works, a)
			os.Remove(w.archivePath(a))
		} else {
			work.cancel() // it is removed when nothing of it is left
		}
	}
	if !w.ready || w.now() >= w.leaseEnd || w.ctx.Err() != nil || !w.updateLeashLocked() {
		return
	}
	for _, a := range w.wanted {
		if w.works[a] == nil {
			w.startLocked(a)
		}
	}
}

// updateLeashLocked has to come before any job is started. Returns whether that is safe.
func (w *worker) updateLeashLocked() bool {
	end := time.Duration(0)
	for _, a := range w.wanted {
		if work := w.works[a]; work == nil || !work.status.Done {
			end = w.leaseEnd
		}
	}
	for _, work := range w.works {
		if !work.status.Done {
			end = w.leaseEnd
		}
	}
	return w.tightenLeash(end) == nil
}

func (w *worker) startLocked(a attempt) {
	ctx, cancel := context.WithCancel(w.ctx)
	started := &work{cancel: cancel, status: attemptStatus{attempt: a}}
	w.works[a] = started
	go func() {
		defer cancel()
		status, ok := w.run(ctx, a)
		w.mutex.Lock()
		defer w.mutex.Unlock()
		if ok {
			started.status = status
		} else {
			delete(w.works, a)
			os.Remove(w.archivePath(a))
		}
		w.reconcileLocked()
		if w.now() >= w.leaseEnd && w.countRunningLocked() == 0 {
			w.tightenLeash(0)
		}
		w.announceLocked()
	}()
}

func (w *worker) countRunningLocked() int {
	running := 0
	for _, work := range w.works {
		if !work.status.Done {
			running++
		}
	}
	return running
}

// run returns false if there is no result, because the attempt was ended.
func (w *worker) run(ctx context.Context, a attempt) (attemptStatus, bool) {
	select {
	case w.places <- struct{}{}:
		defer func() { <-w.places }()
	case <-ctx.Done():
		return attemptStatus{}, false
	}
	status := attemptStatus{attempt: a, Done: true}
	result, err := w.executor.execute(ctx, w.plan, a, w.archivePath(a))
	if ctx.Err() != nil {
		return attemptStatus{}, false
	}
	if err == nil {
		status.SHA256, err = sha256Of(w.archivePath(a))
	}
	if err == nil {
		var info os.FileInfo
		if info, err = os.Stat(w.archivePath(a)); err == nil {
			status.Size = info.Size()
		}
	}
	if err != nil { // for example because the disk is full
		result = event{State: couldNotRun, Reason: err.Error()}
		status.Size = 0
	}
	status.Result = result
	if result.State == couldNotRun {
		w.checkMachine(ctx)
	}
	return status, true
}

func (w *worker) checkMachine(ctx context.Context) {
	var err error
	for try := range machineChecks {
		if try > 0 {
			select {
			case <-time.After(checkPause):
			case <-ctx.Done():
			}
		}
		err = w.executor.check(ctx, w.plan)
		if err == nil || ctx.Err() != nil {
			return
		}
	}
	w.mutex.Lock()
	defer w.mutex.Unlock()
	w.ready, w.problem = false, err.Error()
}

// watchLease ends all jobs when the lease does. Results stay: they were made in time.
func (w *worker) watchLease() {
	for {
		select {
		case <-w.ctx.Done():
			return
		case <-time.After(watchInterval):
		}
		w.mutex.Lock()
		if w.now() >= w.leaseEnd {
			for _, work := range w.works {
				if !work.status.Done {
					work.cancel()
				}
			}
		}
		w.mutex.Unlock()
	}
}

func (w *worker) readResult(_ context.Context, boot string, a attempt,
	offset int64) ([]byte, error) {
	if boot != w.boot {
		return nil, errOtherBoot
	}
	w.mutex.Lock()
	work := w.works[a]
	isDone := work != nil && work.status.Done
	w.mutex.Unlock()
	if !isDone {
		return nil, errGone
	}
	file, err := os.Open(w.archivePath(a))
	if err != nil {
		return nil, err
	}
	defer file.Close()
	data := make([]byte, chunkSize)
	count, err := file.ReadAt(data, offset)
	if errors.Is(err, io.EOF) {
		err = nil
	}
	return data[:count], err
}

func (w *worker) end(_ context.Context, boot string, epoch int64) error {
	if err := w.finishFor(boot, epoch); err != nil {
		return err
	}
	w.waitUntilIdle() // our reply means that nothing is running any more
	return nil
}

func (w *worker) finishFor(boot string, epoch int64) error {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	if boot != w.boot {
		return errOtherBoot
	}
	if epoch < w.epoch {
		return errOutdated
	}
	w.finish()
	return nil
}

// isAbandoned says whether nobody has asked for anything in this time.
func (w *worker) isAbandoned(patience time.Duration) bool {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	return w.now() > w.leaseEnd+patience
}

// waitUntilIdle returns when nothing is running any more, after the end.
func (w *worker) waitUntilIdle() {
	for {
		w.mutex.Lock()
		running := w.countRunningLocked()
		news := w.news
		w.mutex.Unlock()
		if running == 0 {
			return
		}
		<-news
	}
}
