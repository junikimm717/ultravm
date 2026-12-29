// SPDX-License-Identifier: GPL-2.0-only
// Tests of what "fvm-web watch" finds suspicious, and what not.

package main

import (
	"strings"
	"testing"
	"time"
)

// history plays the samples of one VM, a second apart, and returns the alerts.
func history(seconds int, sampleAt func(second int) (cpu, memory float64, in, out int64)) string {
	var alerts []string
	w := newWatcher(func(_ time.Time, text string) { alerts = append(alerts, text) })
	w.handle(event{Event: "server", LimitMiB: 1000})
	start := time.Now()
	for second := range seconds {
		cpu, memory, in, out := sampleAt(second)
		cpuSeconds := 0.0
		w.handle(event{
			Event: "vm_sample", VM: 1, Time: start.Add(time.Duration(second) * time.Second),
			CPUPct: &cpu, CPUs: &cpuSeconds, MemoryMiB: &memory, InBytes: &in, OutBytes: &out,
		})
	}
	return strings.Join(alerts, "|")
}

func TestSuspicion(t *testing.T) {
	t.Parallel()
	type sample = func(int) (float64, float64, int64, int64)
	for _, c := range []struct {
		name, want string
		seconds    int
		sample     sample
	}{
		{"quiet", "", 300, func(s int) (float64, float64, int64, int64) {
			return 2, 30, int64(s), int64(s) * 100
		}},
		{"a build of 50 s", "", 300, func(s int) (float64, float64, int64, int64) {
			if s%100 < 50 {
				return 200, 300, 1, 1
			}
			return 0, 300, 1, 1
		}},
		{"a miner", "VM 1 keeps the CPU busy, and nobody is typing", 300,
			func(int) (float64, float64, int64, int64) { return 200, 30, 1, 1 }},
		{"busy while typing", "VM 1 keeps the CPU busy", 300,
			func(s int) (float64, float64, int64, int64) { return 100, 30, int64(s), 1 }},
		{"full memory", "VM 1 is close to its memory limit", 20,
			func(s int) (float64, float64, int64, int64) { return 0, float64(s) * 50, 1, 1 }},
		{"a flood", "VM 1 floods the terminal", 40,
			func(s int) (float64, float64, int64, int64) { return 0, 30, 1, int64(s) * (6 << 20) }},
		{"a short burst", "", 40, func(s int) (float64, float64, int64, int64) {
			return 0, 30, 1, int64(min(s, 5)) * (6 << 20)
		}},
	} {
		if got := history(c.seconds, c.sample); got != c.want {
			t.Errorf("%s: alerts %q, want %q", c.name, got, c.want)
		}
	}
}

func TestSuspiciousStartsAndEndings(t *testing.T) {
	t.Parallel()
	var alerts []string
	w := newWatcher(func(_ time.Time, text string) { alerts = append(alerts, text) })
	now := time.Now()
	for i := range 100 { // one every 6 s is fine
		w.handle(event{Event: "vm_started", Time: now.Add(time.Duration(i) * 6 * time.Second)})
	}
	w.handle(event{Event: "vm_ended", VM: 1, Reason: "logout"})
	if len(alerts) != 0 {
		t.Errorf("alerts without a reason: %q", alerts)
	}
	for range 30 {
		w.handle(event{Event: "vm_started", Time: now.Add(time.Hour)})
	}
	w.handle(event{Event: "vm_ended", VM: 2, Reason: "crash"})
	if len(alerts) != 2 {
		t.Errorf("want one alert for the starts and one for the crash, got %q", alerts)
	}
}

func TestSlowness(t *testing.T) {
	t.Parallel()
	for _, c := range []struct {
		name                     string
		readyMs, networkMs, vmMs float64
		seconds                  int
		want                     string
	}{
		{"fast", 200, 40, 2, 60, ""},
		{"slow for a moment", 200, 900, 2, 5, ""},
		{"bad network", 200, 900, 2, 60, "VM 1 is slow for its visitor, because of the network"},
		{"overloaded server", 200, 40, 700, 60, "VM 1 is slow for its visitor, because of the VM"},
		{"slow to load", 8000, 40, 2, 60,
			"VM 1 was ready only after 8.0 s (page 1.0 s, connection -, VM 6.0 s)"},
	} {
		var alerts []string
		w := newWatcher(func(_ time.Time, text string) { alerts = append(alerts, text) })
		zero, bytes, start := 0.0, int64(1), time.Now()
		for second := range c.seconds {
			w.handle(event{
				Event: "vm_sample", VM: 1, Time: start.Add(time.Duration(second) * time.Second),
				CPUPct: &zero, CPUs: &zero, MemoryMiB: &zero, InBytes: &bytes, OutBytes: &bytes,
				NetworkMs: &c.networkMs, VMMs: &c.vmMs,
				ReadyMs: c.readyMs, PageMs: 1000, StartMs: 6000,
			})
		}
		if got := strings.Join(alerts, "|"); got != c.want {
			t.Errorf("%s: alerts %q, want %q", c.name, got, c.want)
		}
	}
}
