// SPDX-License-Identifier: GPL-2.0-only
// This file streams how the VMs perform to programs that connect to a TCP port, as one JSON object
// per line, and to visitors who want to see it about their own VM. Nothing is stored. While nobody
// looks, nothing is measured either, except for two counters and two points in time per VM.

package main

import (
	"context"
	"encoding/json"
	"fmt"
	"log"
	"net"
	"os"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"time"
)

const (
	sampleInterval = time.Second
	maxReaders     = 16
	// Lines that a reader may be behind. Then it is disconnected, so that it cannot slow us down.
	readerBacklog  = 1024
	sendTimeout    = 10 * time.Second
	ticksPerSecond = 100 // the unit of CPU time in /proc, on every Linux that KVM runs on
)

// event is what readers get. Fields that do not apply are left out.
type event struct {
	Event string    `json:"event"` // "server", "vm_started", "vm_sample" or "vm_ended"
	Time  time.Time `json:"time"`

	VM int64 `json:"vm,omitempty"`

	// Until it was usable. See browserTiming
	ReadyMs    float64 `json:"ready_ms,omitempty"`
	RequestMs  float64 `json:"request_ms,omitempty"`
	DocumentMs float64 `json:"document_ms,omitempty"`
	OriginMs   float64 `json:"origin_ms,omitempty"`
	OpenMs     float64 `json:"open_ms,omitempty"`
	PageMs     float64 `json:"page_ms,omitempty"`
	ConnectMs  float64 `json:"connect_ms,omitempty"`
	StartMs    float64 `json:"start_ms,omitempty"` // of the VM, until its first output

	// While it is used
	KeyMs      float64  `json:"key_ms,omitempty"`     // from a key press until it shows
	NetworkMs  *float64 `json:"network_ms,omitempty"` // to the browser and back
	VMMs       *float64 `json:"vm_ms,omitempty"`      // from a key's arrival to the VM's output
	IsAway     bool     `json:"away,omitempty"`       // the connection is broken
	Reconnects int      `json:"reconnects,omitempty"`

	UptimeS   float64  `json:"uptime_s,omitempty"`
	CPUPct    *float64 `json:"cpu_percent,omitempty"` // 100 is one CPU core
	CPUs      *float64 `json:"cpu_s,omitempty"`       // since the start
	MemoryMiB *float64 `json:"memory_mib,omitempty"`  // that it does not share with other VMs
	InBytes   *int64   `json:"terminal_in_bytes,omitempty"`
	OutBytes  *int64   `json:"terminal_out_bytes,omitempty"`
	Unshown   *int64   `json:"unshown_bytes,omitempty"` // output that the browser is behind
	Reason    string   `json:"reason,omitempty"`

	VMs          *int     `json:"vms,omitempty"`
	MaxVMs       int      `json:"max_vms,omitempty"`
	LimitMiB     int      `json:"vm_memory_limit_mib,omitempty"` // for each: memory and disk writes
	AvailableMiB int      `json:"host_available_mib,omitempty"`
	Load         *float64 `json:"host_load_1m,omitempty"`
}

// vmMetrics is what we know about a running VM.
type vmMetrics struct {
	number            int64
	pid               int // of fvm; the VM is a child of that
	started           time.Time
	startedMicros     atomic.Int64 // from the start to the first output, 0 before that
	inBytes, outBytes atomic.Int64
	unshown           *atomic.Int64
	watched           atomic.Bool // the visitor wants to see samples
	forVisitor        chan event
	latency           latency
	measure           chan struct{} // has something in it when it is time to ask the browser

	// Only for the sampler
	lastCPU    float64
	lastSample time.Time
}

type telemetry struct {
	maxVMs, limitMiB int
	mutex            sync.Mutex
	vms              map[int64]*vmMetrics
	readers          map[chan []byte]bool
	wanted           chan struct{} // has something in it when somebody has started looking
}

func newTelemetry(maxVMs, limitMiB int) *telemetry {
	return &telemetry{
		maxVMs:   maxVMs,
		limitMiB: limitMiB,
		vms:      map[int64]*vmMetrics{},
		readers:  map[chan []byte]bool{},
		wanted:   make(chan struct{}, 1),
	}
}

func rounded(value float64) *float64 {
	value = float64(int64(value*100+0.5)) / 100
	return &value
}

// ---- what sessions report

func (t *telemetry) add(vm *vmMetrics) {
	t.mutex.Lock()
	defer t.mutex.Unlock()
	t.vms[vm.number] = vm
}

func (t *telemetry) remove(vm *vmMetrics, reason string) {
	t.mutex.Lock()
	delete(t.vms, vm.number)
	t.mutex.Unlock()
	if t.hasReaders() {
		ended := vm.describe("vm_ended")
		ended.Reason = reason
		t.publish(ended)
	}
}

func (t *telemetry) countOutput(vm *vmMetrics, bytes int) {
	vm.latency.printed()
	vm.outBytes.Add(int64(bytes))
	if vm.startedMicros.Load() == 0 {
		vm.startedMicros.Store(max(time.Since(vm.started).Microseconds(), 1))
		if t.hasReaders() {
			t.publish(vm.describe("vm_started"))
		}
	}
}

func (vm *vmMetrics) describe(name string) event {
	in, out := vm.inBytes.Load(), vm.outBytes.Load()
	e := event{
		Event: name, Time: time.Now(), VM: vm.number,
		StartMs: float64(vm.startedMicros.Load()) / 1000,
		UptimeS: *rounded(time.Since(vm.started).Seconds()),
		InBytes: &in, OutBytes: &out,
	}
	vm.latency.describe(&e)
	return e
}

// ---- readers

func (t *telemetry) hasReaders() bool {
	t.mutex.Lock()
	defer t.mutex.Unlock()
	return len(t.readers) > 0
}

func (t *telemetry) publish(e event) {
	line, err := json.Marshal(e)
	if err != nil {
		log.Printf("telemetry: %v", err)
		return
	}
	line = append(line, '\n')
	t.mutex.Lock()
	defer t.mutex.Unlock()
	for reader := range t.readers {
		select {
		case reader <- line:
		default:
			delete(t.readers, reader)
			close(reader)
		}
	}
}

func (t *telemetry) subscribe() (chan []byte, bool) {
	t.mutex.Lock()
	defer t.mutex.Unlock()
	if len(t.readers) >= maxReaders {
		return nil, false
	}
	reader := make(chan []byte, readerBacklog)
	t.readers[reader] = true
	t.wakeSampler()
	return reader, true
}

func (t *telemetry) wakeSampler() {
	select {
	case t.wanted <- struct{}{}:
	default: // it has not even noticed the last time yet
	}
}

func (t *telemetry) setWatched(vm *vmMetrics, watched bool) {
	vm.watched.Store(watched)
	if watched {
		t.wakeSampler()
	}
}

// lookedAt returns the VMs that somebody wants to see.
func (t *telemetry) lookedAt() []*vmMetrics {
	t.mutex.Lock()
	defer t.mutex.Unlock()
	var vms []*vmMetrics
	for _, vm := range t.vms {
		if len(t.readers) > 0 || vm.watched.Load() {
			vms = append(vms, vm)
		}
	}
	return vms
}

func (t *telemetry) unsubscribe(reader chan []byte) {
	t.mutex.Lock()
	defer t.mutex.Unlock()
	if t.readers[reader] {
		delete(t.readers, reader)
		close(reader)
	}
}

func (t *telemetry) serveReader(connection net.Conn) {
	defer connection.Close()
	reader, ok := t.subscribe()
	if !ok {
		return
	}
	defer t.unsubscribe(reader)
	go func() {
		// Readers have nothing to say. This only notices when they leave.
		var ignored [512]byte
		for {
			if _, err := connection.Read(ignored[:]); err != nil {
				t.unsubscribe(reader)
				return
			}
		}
	}()
	for line := range reader {
		connection.SetWriteDeadline(time.Now().Add(sendTimeout))
		if _, err := connection.Write(line); err != nil {
			return
		}
	}
}

// serve returns when the listener is closed, which happens at the end of the context.
func (t *telemetry) serve(ctx context.Context, listener net.Listener) {
	context.AfterFunc(ctx, func() { listener.Close() })
	for {
		connection, err := listener.Accept()
		if ctx.Err() != nil {
			return
		}
		if err != nil {
			log.Printf("telemetry: %v", err)
			time.Sleep(time.Second)
			continue
		}
		go t.serveReader(connection)
	}
}

// ---- measuring

func (t *telemetry) sampleWhileWanted(ctx context.Context) {
	for {
		select {
		case <-t.wanted:
		case <-ctx.Done():
			return
		}
		ticker := time.NewTicker(sampleInterval)
		for t.sample() && ctx.Err() == nil {
			<-ticker.C
		}
		ticker.Stop()
	}
}

// sample returns whether there was anybody to measure for.
func (t *telemetry) sample() bool {
	vms, hasReaders := t.lookedAt(), t.hasReaders()
	for _, vm := range vms {
		sample := vm.sample()
		if hasReaders {
			t.publish(sample)
		}
		if vm.watched.Load() {
			select {
			case vm.forVisitor <- sample:
			default: // the visitor's connection is slow
			}
		}
	}
	if hasReaders {
		t.publishServer(len(vms))
	}
	return hasReaders || len(vms) > 0
}

func (t *telemetry) publishServer(count int) {
	server := event{
		Event: "server", Time: time.Now(), VMs: &count, MaxVMs: t.maxVMs, LimitMiB: t.limitMiB,
		AvailableMiB: availableMiB(), Load: hostLoad(),
	}
	t.publish(server)
}

func (vm *vmMetrics) sample() event {
	now := time.Now()
	e := vm.describe("vm_sample")
	select {
	case vm.measure <- struct{}{}: // for the next sample
	default:
	}
	unshown := vm.unshown.Load()
	e.Unshown = &unshown
	usage := usageOf(vm.pid)
	e.CPUs, e.MemoryMiB = rounded(usage.cpuSeconds), rounded(usage.memoryMiB)
	elapsed, used := now.Sub(vm.lastSample), usage.cpuSeconds-vm.lastCPU
	if elapsed < 3*sampleInterval && used >= 0 { // not if the last sample is from an earlier reader
		e.CPUPct = rounded(used / elapsed.Seconds() * 100)
	}
	vm.lastCPU, vm.lastSample = usage.cpuSeconds, now
	return e
}

type processUsage struct {
	cpuSeconds, memoryMiB float64
}

// usageOf adds up a process and its descendants: fvm, the hypervisor, and passt if there is a
// network. Zero for those that have just ended.
func usageOf(pid int) processUsage {
	var sum processUsage
	directory := fmt.Sprintf("/proc/%d", pid)
	if stat, err := os.ReadFile(directory + "/stat"); err == nil {
		sum.cpuSeconds = cpuSeconds(string(stat))
	}
	if status, err := os.ReadFile(directory + "/status"); err == nil {
		sum.memoryMiB = ownMemoryMiB(string(status))
	}
	children, _ := os.ReadFile(fmt.Sprintf("%s/task/%d/children", directory, pid))
	for field := range strings.FieldsSeq(string(children)) {
		if child, err := strconv.Atoi(field); err == nil {
			more := usageOf(child)
			sum.cpuSeconds += more.cpuSeconds
			sum.memoryMiB += more.memoryMiB
		}
	}
	return sum
}

func cpuSeconds(stat string) float64 {
	// The name of the program comes second, in parentheses, and can contain anything
	fields := strings.Fields(stat[strings.LastIndexByte(stat, ')')+1:])
	if len(fields) < 13 {
		return 0
	}
	user, _ := strconv.ParseFloat(fields[11], 64)
	system, _ := strconv.ParseFloat(fields[12], 64)
	return (user + system) / ticksPerSecond
}

func ownMemoryMiB(status string) float64 {
	for line := range strings.Lines(status) {
		if value, ok := strings.CutPrefix(line, "RssAnon:"); ok {
			kib, _ := strconv.ParseFloat(strings.Fields(value)[0], 64)
			return kib / 1024
		}
	}
	return 0
}

func hostLoad() *float64 {
	text, err := os.ReadFile("/proc/loadavg")
	if err != nil {
		return nil
	}
	first, _, _ := strings.Cut(string(text), " ")
	load, err := strconv.ParseFloat(first, 64)
	if err != nil {
		return nil
	}
	return &load
}
