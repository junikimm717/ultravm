// SPDX-License-Identifier: GPL-2.0-only
// Runs the jobs, a limited number of them at once, each with an fvm of its own.

package main

import (
	"context"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
)

const (
	fvmTimeLimitStatus = 124 // see "fvm --help"
	fvmFailedStatus    = 125
	progressInterval   = 200 * time.Millisecond
	leftoverTimeLimit  = 5 * time.Second // for output that is still in a pipe
)

// ---- Starting fvm so that it cannot outlive us

type startRequest struct {
	command *exec.Cmd
	result  chan error
}

var startRequests = make(chan startRequest)

// Linux can end a process when its parent dies, however that happens. But by "parent" it means the
// thread, and Go ends threads when it likes. So one that stays starts all of them. fvm takes its VM
// along, because that notices when nobody is connected any more.
func keepSpawningThread() {
	go func() {
		runtime.LockOSThread()
		for request := range startRequests {
			request.result <- request.command.Start()
		}
	}()
}

func startBound(command *exec.Cmd) error {
	command.SysProcAttr = &syscall.SysProcAttr{
		Pdeathsig: syscall.SIGKILL,
		Setpgid:   true, // Ctrl-C is for us, and we end the jobs in order
	}
	request := startRequest{command, make(chan error)}
	startRequests <- request
	return <-request.result
}

// ---- One job

// limitedFile keeps the start of the output. The rest is read all the same: the command would
// otherwise wait forever until somebody does.
type limitedFile struct {
	file      *os.File
	left      int64
	truncated bool
}

func (l *limitedFile) Write(data []byte) (int, error) {
	kept := data
	if int64(len(kept)) > l.left {
		kept = kept[:l.left]
		l.truncated = true
	}
	written, err := l.file.Write(kept)
	l.left -= int64(written)
	if err != nil {
		return written, err
	}
	return len(data), nil
}

func (s *swarm) networkArguments() []string {
	var arguments []string
	if s.Network != "" {
		arguments = append(arguments, "-n", s.Network)
	}
	for _, server := range s.Allowed {
		arguments = append(arguments, "--allow", server)
	}
	return arguments
}

// fvmArguments needs the directory for the results of the job.
func (s *swarm) fvmArguments(j job, directory string) []string {
	input := s.input(j)
	arguments := []string{"run", "-t", strconv.FormatFloat(s.TimeLimit, 'f', -1, 64)}
	if s.TimeLimit == 0 {
		arguments = arguments[:1]
	}
	add := func(option, value string) {
		if value != "" {
			arguments = append(arguments, option, value)
		}
	}
	arguments = append(arguments, s.networkArguments()...)
	add("-q", s.DiskWrites)
	add("-w", s.Directory)
	add("-i", strings.ReplaceAll(s.Input, inputMark, input))
	if s.Output != "" {
		add("-o", s.Output+"="+filepath.Join(directory, "files"))
	}
	for _, variable := range s.Variables {
		add("-e", variable)
	}
	add("-e", "ULTRAVM_JOB="+strconv.Itoa(int(j)))
	add("-e", "ULTRAVM_INPUT="+input)
	arguments = append(arguments, s.imageToRun(), "--")
	for _, word := range s.Command {
		arguments = append(arguments, strings.ReplaceAll(word, inputMark, input))
	}
	return arguments
}

func (s *swarm) classify(err error) (jobState, *int) {
	status := 0
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		status = exit.ExitCode()
	}
	switch {
	case status < 0 || status == fvmFailedStatus || (err != nil && exit == nil):
		return couldNotRun, nil
	case status == fvmTimeLimitStatus && s.TimeLimit > 0:
		return timedOut, nil
	case status == 0:
		return succeeded, &status
	}
	return failedState, &status
}

// execute runs a job, with its results in a directory that it creates. Returns an error only if the
// job has not run. If ctx has ended, the result says nothing about the job.
func (s *swarm) execute(ctx context.Context, fvm string, j job, directory string) (event, error) {
	if err := os.Mkdir(directory, 0o700); err != nil {
		return event{}, err
	}
	var outputs [2]*limitedFile
	for i, name := range []string{"out", "err"} {
		file, err := os.Create(filepath.Join(directory, name))
		if err != nil {
			return event{}, err
		}
		defer file.Close()
		outputs[i] = &limitedFile{file: file, left: s.OutputLimit << 20}
	}
	command := exec.CommandContext(ctx, fvm, s.fvmArguments(j, directory)...)
	command.Dir = s.WorkingDir
	command.Stdout, command.Stderr = outputs[0], outputs[1]
	command.WaitDelay = leftoverTimeLimit

	begin := time.Now()
	if err := startBound(command); err != nil {
		return event{}, fmt.Errorf("cannot run %s: %w", fvm, err)
	}
	err := command.Wait()
	result := event{Job: j, Input: s.input(j), Seconds: time.Since(begin).Seconds()}
	result.State, result.Exit = s.classify(err)
	result.Truncated = outputs[0].truncated || outputs[1].truncated
	return result, nil
}

// runJob returns an error only if there is no point in going on with the others.
func (s *swarm) runJob(ctx context.Context, fvm string, j job, record *recorder) error {
	directory := s.jobDirectory(j)
	if err := os.RemoveAll(directory); err != nil { // from an earlier try
		return err
	}
	if err := record.add(event{Job: j, Input: s.input(j), State: running}); err != nil {
		return err
	}
	result, err := s.execute(ctx, fvm, j, directory)
	if ctx.Err() != nil {
		return nil
	}
	if err != nil {
		return err
	}
	return record.add(result)
}

// ---- All of them

// tryImage finds problems that all jobs would have. It also makes the snapshot if that is missing.
func tryImage(fvm string, s *swarm) error {
	arguments := []string{"run", "-t", "60"}
	if s.DiskWrites != "" {
		arguments = append(arguments, "-q", s.DiskWrites)
	}
	arguments = append(arguments, s.networkArguments()...)
	command := exec.Command(fvm, append(arguments, s.imageToRun(), "--", "true")...)
	command.Dir = s.WorkingDir
	complaints := &lastWords{} // a person may read them on another computer
	command.Stderr = complaints
	if err := command.Run(); err != nil {
		return fmt.Errorf("cannot start a VM: %s", complaints)
	}
	return nil
}

func (s *swarm) work(ctx context.Context, fvm string, jobs []job, record *recorder) error {
	ctx, cancel := context.WithCancelCause(ctx)
	defer cancel(nil)
	queue := make(chan job)
	var workers sync.WaitGroup
	atOnce := s.AtOnce
	if atOnce == 0 {
		atOnce = runtime.NumCPU()
	}
	for range min(atOnce, len(jobs)) {
		workers.Add(1)
		go func() {
			defer workers.Done()
			for j := range queue {
				if err := s.runJob(ctx, fvm, j, record); err != nil {
					cancel(err)
				}
			}
		}()
	}
	for _, j := range jobs {
		select {
		case queue <- j:
			continue
		case <-ctx.Done():
		}
		break
	}
	close(queue)
	workers.Wait()
	if cause := context.Cause(ctx); cause != nil && !errors.Is(cause, context.Canceled) {
		return cause
	}
	return nil
}

func isTerminal(file *os.File) bool {
	info, err := file.Stat()
	return err == nil && info.Mode()&os.ModeCharDevice != 0
}

// showProgress rewrites one line of the terminal until the result is closed.
func (s *swarm) showProgress() (stop func()) {
	if !isTerminal(os.Stderr) {
		return func() {}
	}
	done, finished := make(chan struct{}), make(chan struct{})
	begin := time.Now()
	go func() {
		defer close(finished)
		for {
			if current, err := s.summarize(); err == nil {
				fmt.Fprintf(os.Stderr, "\r\033[K%s, %.0f s", describeCounts(current.Counts),
					time.Since(begin).Seconds())
			}
			select {
			case <-done:
				fmt.Fprint(os.Stderr, "\r\033[K")
				return
			case <-time.After(progressInterval):
			}
		}
	}()
	return func() { close(done); <-finished }
}

// selectJobs returns those whose last state is wanted.
func (s *swarm) selectJobs(isWanted func(jobState) bool) ([]job, error) {
	events, err := s.readRecord()
	var jobs []job
	for _, e := range events {
		if isWanted(e.State) {
			jobs = append(jobs, e.Job)
		}
	}
	return jobs, err
}

// stopSignals are those that end us, except if our caller wants us to ignore them, like nohup.
func stopSignals() []os.Signal {
	var signals []os.Signal
	for _, candidate := range []os.Signal{os.Interrupt, syscall.SIGTERM, syscall.SIGHUP} {
		if !signal.Ignored(candidate) {
			signals = append(signals, candidate)
		}
	}
	return signals
}

func runJobs(fvm string, s *swarm, isWanted func(jobState) bool, asJSON bool) (int, error) {
	lock, err := s.lock()
	if err != nil {
		return ultravmFailed, err
	}
	defer lock.Close()
	jobs, err := s.selectJobs(isWanted)
	if err != nil {
		return ultravmFailed, err
	}
	record, err := s.openRecord()
	if err != nil {
		return ultravmFailed, err
	}
	ctx, cancel := signal.NotifyContext(context.Background(), stopSignals()...)
	defer cancel()
	stopProgress := s.showProgress()
	if len(s.Machines) > 0 {
		err = s.runOnMachines(ctx, record, isWanted)
	} else {
		err = s.work(ctx, fvm, jobs, record)
	}
	stopProgress()
	if err != nil {
		return ultravmFailed, err
	}
	lock.Close()
	result, err := s.summarize()
	if err != nil {
		return ultravmFailed, err
	}
	if err := result.print(os.Stdout, asJSON); err != nil {
		return ultravmFailed, err
	}
	if result.allSucceeded() {
		return allSucceeded, nil
	}
	return someDidNot, nil
}
