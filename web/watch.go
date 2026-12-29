// SPDX-License-Identifier: GPL-2.0-only
// This file is "fvm-web watch": it reads the telemetry of a running server, and shows it as a
// table that is always up to date. If its output is not a terminal, it only prints the alerts.

package main

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"maps"
	"net"
	"os"
	"slices"
	"strings"
	"time"
)

const (
	defaultTelemetryAddress = "127.0.0.1:8081"
	shownAlerts             = 10
	silenceLimit            = 5 * time.Second // the server sends something every second
	retryInterval           = 2 * time.Second

	clearScreen = "\x1b[H\x1b[2J"
	bold        = "\x1b[1m"
	red         = "\x1b[1;31m"
	plain       = "\x1b[0m"
	bell        = "\a"
)

func watch(arguments []string) error {
	address := defaultTelemetryAddress
	if len(arguments) > 1 || (len(arguments) == 1 && strings.HasPrefix(arguments[0], "-")) {
		return errors.New("usage: fvm-web watch [ADDRESS]    (default: " + address + ")")
	}
	if len(arguments) == 1 {
		address = arguments[0]
	}
	info, err := os.Stdout.Stat()
	v := &viewer{isTerminal: err == nil && info.Mode()&os.ModeCharDevice != 0}
	if err := v.follow(address); err != nil && !v.wasConnected {
		return fmt.Errorf("%w. Is fvm-web running, with this -telemetry?", err)
	}
	for { // the server can come back
		v.alert(time.Now(), "NO TELEMETRY: the server has ended, hangs or cannot be reached")
		for v.wasConnected = false; !v.wasConnected; time.Sleep(retryInterval) {
			v.follow(address)
		}
	}
}

// viewer shows what a watcher finds.
type viewer struct {
	isTerminal   bool
	wasConnected bool
	alerts       []string
}

func (v *viewer) alert(at time.Time, text string) {
	line := at.Local().Format(time.TimeOnly) + "  " + text
	if !v.isTerminal {
		fmt.Println(line)
		return
	}
	v.alerts = append(v.alerts, line)
	v.alerts = v.alerts[max(0, len(v.alerts)-shownAlerts):]
	fmt.Print(bell + red + line + plain + "\n") // the next table replaces this
}

// follow returns when the server sends nothing for too long, or the connection breaks.
func (v *viewer) follow(address string) error {
	connection, err := net.DialTimeout("tcp", address, silenceLimit)
	if err != nil {
		return err
	}
	defer connection.Close()
	w := newWatcher(v.alert)
	lines := bufio.NewScanner(connection)
	for {
		connection.SetReadDeadline(time.Now().Add(silenceLimit))
		if !lines.Scan() {
			return errors.New("the server sends nothing more")
		}
		var e event
		if err := json.Unmarshal(lines.Bytes(), &e); err != nil {
			return fmt.Errorf("%s does not send telemetry: %w", address, err)
		}
		if !v.wasConnected {
			v.wasConnected = true
			v.alert(time.Now(), "watching")
		}
		w.handle(e)
		if v.isTerminal && e.Event == "server" { // comes after the samples
			fmt.Print(clearScreen + w.table() + alertList(v.alerts))
		}
	}
}

func (w *watcher) table() string {
	var out strings.Builder
	s := w.server
	fmt.Fprintf(&out, "%s%d of %d VMs%s   free memory: %d MiB   load: %.2f   %s\n", bold,
		*s.VMs, s.MaxVMs, plain, s.AvailableMiB, *s.Load, s.Time.Local().Format(time.TimeOnly))
	fmt.Fprintf(&out, "ready after: %s   typing delay: %s\n\n",
		summary(w.readyMs), summary(w.currentKeyMs()))
	fmt.Fprintf(&out, "%s%22s%27s%45s%s\n", bold, "", "TYPING DELAY", "READY AFTER", plain)
	fmt.Fprintf(&out, "%5s %8s %7s%s%s %6s %6s %9s\n", "VM", "running", "breaks",
		cells("total", "network", "VM"), cells("total", "document", "page", "connect", "VM"),
		"CPU %", "MiB", "output/s")
	for _, number := range slices.Sorted(maps.Keys(w.vms)) {
		vm := w.vms[number]
		row := vm.row()
		if len(vm.alerts) > 0 {
			kinds := slices.Sorted(maps.Values(vm.alerts))
			row = red + row + "  " + strings.Join(kinds, "; ") + plain
		}
		out.WriteString(row + "\n")
	}
	return out.String()
}

func (vm *watchedVM) row() string {
	e := vm.last
	cpu := "-"
	if e.CPUPct != nil {
		cpu = fmt.Sprintf("%.0f", *e.CPUPct)
	}
	network := duration(valueOf(e.NetworkMs))
	if e.IsAway {
		network = "away"
	}
	running := time.Duration(e.UptimeS * float64(time.Second)).Round(time.Second)
	return fmt.Sprintf("%5d %8s %7d%s%s %6s %6.0f %9s", e.VM, running, e.Reconnects,
		cells(duration(e.KeyMs), network, duration(valueOf(e.VMMs))),
		cells(duration(e.ReadyMs), duration(e.DocumentMs), duration(e.PageMs),
			duration(e.ConnectMs), duration(e.StartMs)),
		cpu, *e.MemoryMiB, readable(vm.outPerS))
}

func cells(texts ...string) string {
	var row strings.Builder
	for _, text := range texts {
		fmt.Fprintf(&row, " %8s", text)
	}
	return row.String()
}

func valueOf(value *float64) float64 {
	if value == nil {
		return 0
	}
	return *value
}

func duration(ms float64) string {
	switch {
	case ms <= 0:
		return "-"
	case ms < 10:
		return fmt.Sprintf("%.1f ms", ms)
	case ms < 1000:
		return fmt.Sprintf("%.0f ms", ms)
	}
	return fmt.Sprintf("%.1f s", ms/1000)
}

func summary(values []float64) string {
	if len(values) == 0 {
		return "-"
	}
	sorted := slices.Sorted(slices.Values(values))
	return fmt.Sprintf("median %s, slowest %s (%d VMs)",
		duration(sorted[len(sorted)/2]), duration(sorted[len(sorted)-1]), len(sorted))
}

func alertList(alerts []string) string {
	return "\n" + bold + "Latest messages" + plain + "\n" + strings.Join(alerts, "\n") + "\n"
}

func readable(bytes float64) string {
	for _, unit := range []string{"B", "KiB", "MiB"} {
		if bytes < 1000 {
			return fmt.Sprintf("%.0f %s", bytes, unit)
		}
		bytes /= 1024
	}
	return fmt.Sprintf("%.1f GiB", bytes)
}
