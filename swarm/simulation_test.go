// SPDX-License-Identifier: GPL-2.0-only
// Runs coordinator and workers in a simulated world, in which time costs nothing and everything
// goes wrong: messages get lost, come twice or minutes late, workers and coordinators crash, and
// clocks disagree. The code is the real one, except for the VMs and the connections.

//go:build go1.25

package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"math/rand/v2"
	"os"
	"path/filepath"
	"strconv"
	"sync"
	"testing"
	"testing/synctest"
	"time"
)

var (
	seeds     = flag.Int("seeds", 300, "how many simulations to run")
	firstSeed = flag.Uint64("first-seed", 1, "the first one, to repeat a failure")
)

const (
	simulatedLease  = 30 * time.Second
	timeOfTrouble   = 15 * time.Minute
	timeToRecover   = 60 * time.Minute // after that, with nothing in the way
	timeToEndVM     = 40 * time.Millisecond
	latestDelivery  = 4 * time.Minute
	simulatedImages = 2 * time.Second
)

// world has all that is random, and watches over the most important rule.
type world struct {
	t     *testing.T
	seed  uint64
	start time.Time

	mutex   sync.Mutex
	random  *rand.Rand
	running map[job]string // by whom
	starts  int
	faults  map[string]int
}

func (w *world) chance(probability float64) bool {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	return time.Since(w.start) < timeOfTrouble && w.random.Float64() < probability
}

func (w *world) duration(limit time.Duration) time.Duration {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	return time.Duration(w.random.Int64N(int64(limit)))
}

func (w *world) count(fault string) {
	w.mutex.Lock()
	defer w.mutex.Unlock()
	w.faults[fault]++
}

// simulatedVMs stands for the VMs of one machine.
type simulatedVMs struct {
	*world
	machine string
}

func (v *simulatedVMs) prepare(ctx context.Context, _ *swarm, input string) error {
	if content, err := os.ReadFile(input); err != nil || len(content) != simulatedInputSize {
		return fmt.Errorf("the input has %d bytes: %w", len(content), err)
	}
	time.Sleep(simulatedImages)
	return nil
}

func (v *simulatedVMs) check(context.Context, *swarm) error { return nil }

func (v *simulatedVMs) execute(ctx context.Context, _ *swarm, a attempt,
	archive string) (event, error) {
	name := fmt.Sprintf("%s, attempt %d", v.machine, a.Number)
	v.mutex.Lock()
	if other := v.running[a.Job]; other != "" {
		v.t.Errorf("seed %d, %v: job %d runs on %s and also on %s", v.seed, time.Since(v.start),
			a.Job, other, name)
	}
	v.running[a.Job] = name
	v.starts++
	v.mutex.Unlock()
	defer func() {
		v.mutex.Lock()
		defer v.mutex.Unlock()
		delete(v.running, a.Job)
	}()
	if v.chance(0.02) {
		time.Sleep(100 * time.Millisecond)
		v.count("VM failed")
		return event{State: couldNotRun, Reason: "simulated"}, nil
	}
	length := v.duration(20 * time.Second)
	if v.chance(0.1) {
		length *= 20 // longer than most partitions
	}
	select {
	case <-time.After(length):
	case <-ctx.Done():
		time.Sleep(timeToEndVM)
		return event{}, ctx.Err()
	}
	exit := 0
	return event{State: succeeded, Exit: &exit, Seconds: length.Seconds()},
		os.WriteFile(archive, []byte("result of "+strconv.Itoa(int(a.Job))), 0o600)
}

// host is a machine: a worker that crashes, and the only connection to it.
type host struct {
	*world
	name      string
	directory string
	offset    time.Duration // of its clock
	speed     float64

	hostMutex   sync.Mutex
	worker      *worker // nil while it is down
	cut         time.Time
	oneWay      bool // requests still arrive, but no replies
	incarnation int
}

func (h *host) now() time.Duration {
	return h.offset + time.Duration(float64(time.Since(h.start))*h.speed)
}

func (h *host) boot() {
	h.hostMutex.Lock()
	defer h.hostMutex.Unlock()
	h.incarnation++
	directory := filepath.Join(h.directory, strconv.Itoa(h.incarnation))
	if err := os.Mkdir(directory, 0o700); err != nil {
		h.t.Error(err)
	}
	h.worker = newWorker(context.Background(), directory, &simulatedVMs{h.world, h.name}, h.now)
}

func (h *host) crash() {
	h.hostMutex.Lock()
	w := h.worker
	h.worker = nil
	h.hostMutex.Unlock()
	if w == nil {
		return
	}
	w.finish()
	w.waitUntilIdle() // Linux ends its VMs before another worker can get the lock
	time.Sleep(h.duration(2 * time.Minute))
	h.boot()
}

// haveTrouble makes crashes and partitions until ctx ends.
func (h *host) haveTrouble(ctx context.Context) {
	for ctx.Err() == nil {
		select {
		case <-time.After(h.duration(3 * time.Minute)):
		case <-ctx.Done():
			return
		}
		switch {
		case h.chance(0.3):
			h.count("worker crashed")
			h.crash()
		case h.chance(0.7):
			h.hostMutex.Lock()
			h.oneWay = h.chance(0.3)
			h.cut = time.Now().Add(h.duration(3 * time.Minute))
			h.hostMutex.Unlock()
			h.count("partition")
		}
	}
}

func (h *host) state() (w *worker, untilHealed time.Duration, oneWay bool) {
	h.hostMutex.Lock()
	defer h.hostMutex.Unlock()
	return h.worker, time.Until(h.cut), h.oneWay
}

var errConnection = errors.New("simulated: no connection")

// link is what a coordinator uses to reach a host. It is dead once that coordinator is.
type link struct {
	*host
	isDead func() bool
}

// deliver calls the worker, sooner or later or never, and returns what gets back in time.
func deliver[T any](ctx context.Context, l *link, call func(*worker) (T, error)) (T, error) {
	var nothing T
	type answer struct {
		value T
		err   error
	}
	answers := make(chan answer, 2)
	send := func(delay time.Duration) {
		time.Sleep(delay)
		w, untilHealed, oneWay := l.state()
		if untilHealed > 0 && !oneWay {
			time.Sleep(untilHealed + l.duration(time.Second)) // TCP tries again and again
			w, _, _ = l.state()
		}
		if w == nil {
			answers <- answer{err: errConnection}
			return
		}
		value, err := call(w)
		if l.chance(0.02) {
			l.count("reply lost")
			return
		}
		if _, untilHealed, _ := l.state(); untilHealed > 0 {
			return
		}
		answers <- answer{value, err}
	}
	switch {
	case l.isDead():
		return nothing, errConnection
	case l.chance(0.02):
		l.count("request lost")
	case l.chance(0.03):
		l.count("request late")
		go send(l.duration(latestDelivery))
	default:
		go send(l.duration(200 * time.Millisecond))
		if l.chance(0.05) {
			l.count("request twice")
			go send(l.duration(latestDelivery))
		}
	}
	select {
	case a := <-answers:
		return a.value, a.err
	case <-ctx.Done():
		return nothing, ctx.Err()
	}
}

func (l *link) hello(ctx context.Context, r helloRequest) (helloReply, error) {
	return deliver(ctx, l, func(w *worker) (helloReply, error) { return w.hello(ctx, r) })
}

func (l *link) sync(ctx context.Context, r syncRequest) (syncReply, error) {
	// The worker does not notice that nobody waits any more
	return deliver(ctx, l, func(w *worker) (syncReply, error) {
		return w.sync(context.Background(), r)
	})
}

func (l *link) putInput(ctx context.Context, boot string, offset int64, data []byte) error {
	_, err := deliver(ctx, l, func(w *worker) (bool, error) {
		return true, w.putInput(ctx, boot, offset, data)
	})
	return err
}

func (l *link) readResult(ctx context.Context, boot string, a attempt,
	offset int64) ([]byte, error) {
	return deliver(ctx, l, func(w *worker) ([]byte, error) {
		data, err := w.readResult(ctx, boot, a, offset)
		if len(data) > 0 && l.chance(0.02) {
			l.count("result damaged")
			data[0] ^= 1
		}
		return data, err
	})
}

func (l *link) end(ctx context.Context, boot string, epoch int64) error {
	_, err := deliver(ctx, l, func(w *worker) (bool, error) {
		return true, w.end(ctx, boot, epoch)
	})
	return err
}

const simulatedInputSize = 3*chunkSize + 17

// coordinate runs one coordinator, until it is done or crashes.
func (w *world) coordinate(s *swarm, hosts []*host, epoch int64, crashAfter time.Duration) bool {
	record, err := s.openRecord()
	if err != nil {
		w.t.Fatal(err)
	}
	defer record.file.Close()
	events, err := s.readRecord()
	if err != nil {
		w.t.Fatal(err)
	}
	input := inputArchive{path: filepath.Join(s.directory, "input.tar"), size: simulatedInputSize}
	if input.sha256, err = sha256Of(input.path); err != nil {
		w.t.Fatal(err)
	}
	c := &cluster{swarm: s, record: record, epoch: epoch, lease: simulatedLease, tries: 1000,
		input: input, persist: func() error { return nil }, note: func(string, ...any) {},
		unpack: func(archive, directory string) error {
			return os.Rename(archive, filepath.Join(directory, "out"))
		}}
	ctx, cancel := context.WithTimeout(context.Background(), crashAfter)
	defer cancel()
	for _, h := range hosts {
		connect := func() workerAPI { return &link{h, func() bool { return ctx.Err() != nil }} }
		c.machines = append(c.machines, newMachine(h.name, connect))
	}
	c.takeOver(events, func(state jobState) bool { return state != succeeded })
	if err := c.run(ctx); err != nil {
		w.t.Errorf("seed %d: the coordinator gave up: %v", w.seed, err)
	}
	return ctx.Err() == nil
}

func (w *world) checkResults(s *swarm) {
	ends, history := map[job]int{}, map[job][]event{}
	text, err := os.ReadFile(filepath.Join(s.directory, recordFile))
	if err != nil {
		w.t.Fatal(err)
	}
	for _, e := range parseEvents(text) {
		history[e.Job] = append(history[e.Job], e)
		if e.State != running {
			ends[e.Job]++
		}
	}
	for number := range s.Inputs {
		j := job(number + 1)
		out, err := os.ReadFile(filepath.Join(s.jobDirectory(j), "out"))
		if wanted := "result of " + strconv.Itoa(int(j)); err != nil || string(out) != wanted {
			files, _ := filepath.Glob(filepath.Join(s.directory, "*"))
			w.t.Errorf("seed %d: job %d has the result %q, %v. Its history: %+v, the files: %q",
				w.seed, j, out, err, history[j], files)
		}
		if ends[j] != 1 {
			w.t.Errorf("seed %d: job %d ended %d times", w.seed, j, ends[j])
		}
	}
}

func simulate(t *testing.T, seed uint64) *world {
	directory, err := os.MkdirTemp("/dev/shm", "ultravm-simulation")
	if err != nil {
		t.Fatal(err)
	}
	defer os.RemoveAll(directory)
	w := &world{t: t, seed: seed, start: time.Now(), random: rand.New(rand.NewPCG(seed, 0)),
		running: map[job]string{}, faults: map[string]int{}}
	s := &swarm{directory: filepath.Join(directory, "results"), AtOnce: 1 + int(seed%3)}
	for number := range 10 + int(w.duration(50)) {
		s.Inputs = append(s.Inputs, strconv.Itoa(number+1))
	}
	if err := s.create(); err != nil {
		t.Fatal(err)
	}
	input := make([]byte, simulatedInputSize)
	if err := os.WriteFile(filepath.Join(s.directory, "input.tar"), input, 0o600); err != nil {
		t.Fatal(err)
	}
	troubled, cancel := context.WithTimeout(context.Background(), timeOfTrouble)
	defer cancel()
	var hosts []*host
	var troubles sync.WaitGroup
	for number := range 2 + int(seed%5) {
		h := &host{world: w, name: fmt.Sprintf("machine %d", number), oneWay: false,
			directory: filepath.Join(directory, strconv.Itoa(number)),
			offset:    w.duration(1000 * time.Hour),
			speed:     0.995 + w.duration(time.Second).Seconds()/100}
		if err := os.Mkdir(h.directory, 0o700); err != nil {
			t.Fatal(err)
		}
		h.boot()
		hosts = append(hosts, h)
		troubles.Add(1)
		go func() {
			defer troubles.Done()
			h.haveTrouble(troubled)
		}()
	}
	for epoch := int64(1); ; epoch++ {
		life := time.Hour + timeToRecover
		if w.chance(0.7) {
			life = w.duration(8 * time.Minute)
		}
		if w.coordinate(s, hosts, epoch, life) {
			break
		}
		w.count("coordinator crashed")
		if time.Since(w.start) > timeOfTrouble+timeToRecover {
			t.Errorf("seed %d: not done %v after the last fault", seed, timeToRecover)
			break
		}
		time.Sleep(w.duration(time.Minute))
	}
	cancel()
	troubles.Wait()
	time.Sleep(2 * latestDelivery) // whatever arrives now must not start anything
	w.checkResults(s)
	for _, h := range hosts {
		if worker, _, _ := h.state(); worker != nil {
			worker.finish()
			worker.waitUntilIdle()
		}
	}
	return w
}

func TestSimulatedDisasters(t *testing.T) {
	var mutex sync.Mutex
	faults, starts, jobs := map[string]int{}, 0, 0
	t.Run("seeds", func(t *testing.T) {
		for seed := *firstSeed; seed < *firstSeed+uint64(*seeds); seed++ {
			t.Run(strconv.FormatUint(seed, 10), func(t *testing.T) {
				t.Parallel()
				synctest.Test(t, func(t *testing.T) {
					w := simulate(t, seed)
					mutex.Lock()
					defer mutex.Unlock()
					w.mutex.Lock()
					defer w.mutex.Unlock()
					for fault, count := range w.faults {
						faults[fault] += count
					}
					starts += w.starts
					jobs++
				})
			})
		}
	})
	t.Logf("%d simulations, %d VMs, faults: %v", jobs, starts, faults)
	for _, fault := range []string{"partition", "worker crashed", "coordinator crashed",
		"request lost", "request late", "request twice", "reply lost", "result damaged",
		"VM failed"} {
		if faults[fault] == 0 && !t.Failed() {
			t.Errorf("there was no fault of the kind %q, so this has not been tested", fault)
		}
	}
}
