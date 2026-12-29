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
	fmt.Fprintf(&out, "%s%d of %d VMs%s   free memory: %d MiB   load: %.2f   %s\n\n", bold,
		*s.VMs, s.MaxVMs, plain, s.AvailableMiB, *s.Load, s.Time.Local().Format(time.TimeOnly))
	fmt.Fprintf(&out, "%6s %9s %8s %7s %9s %9s %10s\n",
		"VM", "running", "start ms", "CPU %", "CPU s", "MiB", "output/s")
	for _, number := range slices.Sorted(maps.Keys(w.vms)) {
		vm := w.vms[number]
		e := vm.last
		cpu := "-"
		if e.CPUPct != nil {
			cpu = fmt.Sprintf("%.0f", *e.CPUPct)
		}
		running := time.Duration(e.UptimeS * float64(time.Second)).Round(time.Second)
		row := fmt.Sprintf("%6d %9s %8.1f %7s %9.1f %9.0f %10s",
			number, running, e.StartMs, cpu, *e.CPUs, *e.MemoryMiB, readable(vm.outPerS))
		if len(vm.alerts) > 0 {
			kinds := slices.Sorted(maps.Values(vm.alerts))
			row = red + row + "  " + strings.Join(kinds, "; ") + plain
		}
		out.WriteString(row + "\n")
	}
	return out.String()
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
