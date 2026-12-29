// SPDX-License-Identifier: GPL-2.0-only
// The record of what has happened to each job, and the summary of it.

package main

import (
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"text/tabwriter"
)

const (
	recordFile = "jobs.jsonl"
	mostShown  = 20 // jobs that did not succeed, before we refer to --json
	tailLength = 4096
)

type jobState string

const (
	waiting     jobState = "waiting"
	running     jobState = "running"
	succeeded   jobState = "succeeded"
	failedState jobState = "failed"
	timedOut    jobState = "timed out"
	couldNotRun jobState = "could not run" // the VM or fvm failed, not the command
	interrupted jobState = "interrupted"   // was running when the swarm ended
)

var allStates = []jobState{
	succeeded, failedState, timedOut, couldNotRun, interrupted, running, waiting,
}

// event is one line of the record. The last one about a job counts.
type event struct {
	Job       job      `json:"job"`
	Input     string   `json:"input"`
	State     jobState `json:"state"`
	Exit      *int     `json:"exit_status,omitempty"`
	Seconds   float64  `json:"seconds,omitempty"`
	Truncated bool     `json:"output_truncated,omitempty"`
	Reason    string   `json:"reason,omitempty"` // if it could not run
	// Only if the swarm runs on several machines. See protocol.go.
	Machine string `json:"machine,omitempty"`
	Boot    string `json:"boot,omitempty"`
	Attempt int    `json:"attempt,omitempty"`
}

// recorder appends to the record, for many jobs at once.
type recorder struct {
	mutex sync.Mutex
	file  *os.File
}

func (s *swarm) openRecord() (*recorder, error) {
	path := filepath.Join(s.directory, recordFile)
	file, err := os.OpenFile(path, os.O_RDWR|os.O_APPEND|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	// If we were killed in the middle of a line, the next one must not be added to it
	_, err = file.WriteString("\n")
	return &recorder{file: file}, err
}

func (r *recorder) add(e event) error {
	line, err := json.Marshal(e)
	if err != nil {
		return err
	}
	r.mutex.Lock()
	defer r.mutex.Unlock()
	_, err = r.file.Write(append(line, '\n'))
	return err
}

// addDurably returns when a power failure can no longer undo it.
func (r *recorder) addDurably(events []event) error {
	if len(events) == 0 {
		return nil
	}
	for _, e := range events {
		if err := r.add(e); err != nil {
			return err
		}
	}
	return r.file.Sync()
}

// readRecord returns the last event of each job, at the index of its number minus 1.
func (s *swarm) readRecord() ([]event, error) {
	events := make([]event, len(s.Inputs))
	for i, input := range s.Inputs {
		events[i] = event{Job: job(i + 1), Input: input, State: waiting}
	}
	text, err := os.ReadFile(filepath.Join(s.directory, recordFile))
	if errors.Is(err, os.ErrNotExist) {
		return events, nil
	}
	for _, e := range parseEvents(text) {
		if e.Job >= 1 && int(e.Job) <= len(events) {
			events[e.Job-1] = e
		}
	}
	return events, err
}

// parseEvents leaves out what is not complete, because somebody was killed while writing it.
func parseEvents(text []byte) []event {
	var events []event
	for line := range bytes.Lines(text) {
		var e event
		if json.Unmarshal(line, &e) == nil {
			events = append(events, e)
		}
	}
	return events
}

type summary struct {
	Directory string           `json:"results"`
	Running   bool             `json:"running"`
	Counts    map[jobState]int `json:"counts"`
	Jobs      []event          `json:"jobs"`
}

func (s *swarm) summarize() (*summary, error) {
	// In this order: if it ends in between, we see its last events
	isRunning, err := s.isRunning()
	if err != nil {
		return nil, err
	}
	events, err := s.readRecord()
	if err != nil {
		return nil, err
	}
	result := &summary{s.directory, isRunning, map[jobState]int{}, events}
	for i := range events {
		if events[i].State == running && !isRunning {
			events[i].State = interrupted
		}
		result.Counts[events[i].State]++
	}
	return result, nil
}

func (s *summary) allSucceeded() bool { return s.Counts[succeeded] == len(s.Jobs) }

func describeCounts(counts map[jobState]int) string {
	var parts []string
	for _, state := range allStates {
		if counts[state] > 0 {
			parts = append(parts, fmt.Sprintf("%d %s", counts[state], state))
		}
	}
	return strings.Join(parts, ", ")
}

func (s *summary) print(output io.Writer, asJSON bool) error {
	if asJSON {
		encoder := json.NewEncoder(output)
		encoder.SetIndent("", " ")
		return encoder.Encode(s)
	}
	state := "ended"
	if s.Running {
		state = "running"
	}
	fmt.Fprintf(output, "%s (%s): %s\n", s.Directory, state, describeCounts(s.Counts))
	s.printProblems(output)
	return nil
}

func (s *summary) printProblems(output io.Writer) {
	table := tabwriter.NewWriter(output, 0, 0, 2, ' ', 0)
	shown, problems := 0, 0
	for _, e := range s.Jobs {
		if e.State != failedState && e.State != timedOut && e.State != couldNotRun {
			continue
		}
		problems++
		if shown == mostShown {
			continue
		}
		shown++
		directory := fmt.Sprintf("%04d", e.Job)
		status := string(e.State)
		if e.State == failedState && e.Exit != nil {
			status = fmt.Sprintf("exit %d", *e.Exit)
		}
		reason := lastLine(filepath.Join(s.Directory, directory, "err"))
		fmt.Fprintf(table, "  %s\t%s\t%.1f s\t%s\t%s\n", directory, status, e.Seconds,
			printable(e.Input, 30), printable(reason, 80))
	}
	table.Flush()
	if problems > shown {
		fmt.Fprintf(output, "  ... and %d more; ultravm show --json has all\n", problems-shown)
	}
}

func lastLine(path string) string {
	file, err := os.Open(path)
	if err != nil {
		return ""
	}
	defer file.Close()
	if info, err := file.Stat(); err == nil && info.Size() > tailLength {
		file.Seek(-tailLength, io.SeekEnd)
	}
	tail, _ := io.ReadAll(io.LimitReader(file, tailLength))
	lines := bytes.Split(bytes.TrimSpace(tail), []byte("\n"))
	return string(lines[len(lines)-1])
}

// printable makes text from a VM safe to show in a terminal, which would obey control codes.
func printable(text string, limit int) string {
	characters := []rune(strings.ToValidUTF8(text, "?"))
	if len(characters) > limit {
		characters = append(characters[:limit-1], '…')
	}
	for i, c := range characters {
		if c < ' ' || (c >= 0x7f && c < 0xa0) || (c >= 0x202a && c <= 0x202e) ||
			(c >= 0x2066 && c <= 0x2069) {
			characters[i] = '?'
		}
	}
	return string(characters)
}

// note tells people what happens, below the line with the progress.
func (s *swarm) note(format string, arguments ...any) {
	clearLine := ""
	if isTerminal(os.Stderr) {
		clearLine = "\r\033[K"
	}
	fmt.Fprintf(os.Stderr, clearLine+"ultravm: "+format+"\n", arguments...)
}
