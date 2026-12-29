// SPDX-License-Identifier: GPL-2.0-only
// Swarms on several "machines" with real VMs, while processes are killed and connections fail. Each
// machine is another home directory on this computer, and this test program plays ssh.

package main

import (
	"context"
	"encoding/json"
	"flag"
	"fmt"
	"io"
	"math/rand/v2"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

var chaosTime = flag.Duration("chaos", 15*time.Second, "how long to cause trouble")

const (
	chaosMachines = 6
	chaosJobs     = 400
	chaosLease    = 3 // seconds
	beSSH         = "ULTRAVM_TEST_IS_SSH"
	chaosHomes    = "ULTRAVM_TEST_HOMES"
)

// ---- ssh

// What the file "network" of a machine says about its connections
const (
	networkGood    = ""
	networkCut     = "cut"     // ends them, and refuses new ones
	networkHole    = "hole"    // nothing arrives, but nobody is told
	networkHoleIn  = "hole in" // the same, only for what we send
	networkHoleOut = "hole out"
)

func networkOf(home string) string {
	state, _ := os.ReadFile(filepath.Join(home, "network"))
	return string(state)
}

// relay passes data on, or holds it back, as TCP does if packets get lost.
func relay(to io.WriteCloser, from io.Reader, home, hole string) {
	data := make([]byte, 65536)
	for {
		count, err := from.Read(data)
		for state := networkOf(home); state == networkHole || state == hole; {
			time.Sleep(5 * time.Millisecond)
			state = networkOf(home)
		}
		if _, failure := to.Write(data[:count]); err != nil || failure != nil {
			to.Close()
			return
		}
	}
}

// playSSH gets the name of the machine and the command, which ends with the ID of the swarm.
func playSSH() {
	os.Unsetenv(beSSH)
	home := filepath.Join(os.Getenv(chaosHomes), os.Args[1])
	if networkOf(home) != networkGood {
		fmt.Fprintln(os.Stderr, "test: connection refused")
		os.Exit(255)
	}
	os.Setenv("XDG_CACHE_HOME", filepath.Join(home, "cache"))
	words := strings.Fields(os.Args[2])
	remote := exec.Command(os.Args[0], "connect", words[len(words)-1])
	remote.Stderr = os.Stderr
	remote.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	input, _ := remote.StdinPipe()
	output, _ := remote.StdoutPipe()
	if err := remote.Start(); err != nil {
		fmt.Fprintln(os.Stderr, err)
		os.Exit(255)
	}
	go relay(input, os.Stdin, home, networkHoleIn)
	done := make(chan struct{})
	go func() { relay(os.Stdout, output, home, networkHoleOut); close(done) }()
	for networkOf(home) != networkCut {
		select {
		case <-done:
			os.Exit(0)
		case <-time.After(10 * time.Millisecond):
		}
	}
	remote.Process.Kill()
	os.Exit(255)
}

// ---- The observer

type process struct {
	pid, parent int
	name, state string
}

func allProcesses() []process {
	var all []process
	paths, _ := filepath.Glob("/proc/[0-9]*/stat")
	for _, path := range paths {
		text, _ := os.ReadFile(path) // may have ended
		begin, end := strings.IndexByte(string(text), '('), strings.LastIndexByte(string(text), ')')
		if begin < 0 || end < 0 {
			continue
		}
		p := process{name: string(text[begin+1 : end])}
		fmt.Sscanf(string(text), "%d", &p.pid)
		fmt.Sscanf(string(text[end+1:]), " %s %d", &p.state, &p.parent)
		all = append(all, p)
	}
	return all
}

func argumentsOf(pid int) string {
	text, _ := os.ReadFile(fmt.Sprintf("/proc/%d/cmdline", pid))
	return strings.ReplaceAll(string(text), "\x00", " ")
}

type chaos struct {
	t       *testing.T
	homes   string
	results string
	mark    string // is in the arguments of each fvm of this swarm
	start   time.Time

	mutex  sync.Mutex
	faults map[string]int
}

var jobArgument = regexp.MustCompile(`ULTRAVM_JOB=(\d+)`)

// jobsNow returns the processes of fvm for each job. With each of them, its VM ends.
func (c *chaos) jobsNow() map[string][]int {
	jobs := map[string][]int{}
	for _, p := range allProcesses() {
		if p.name != "fvm" || p.state == "Z" || p.state == "X" {
			continue
		}
		arguments := argumentsOf(p.pid)
		found := jobArgument.FindStringSubmatch(arguments)
		if found != nil && strings.Contains(arguments, c.mark) {
			jobs[found[1]] = append(jobs[found[1]], p.pid)
		}
	}
	return jobs
}

func (c *chaos) observe(ctx context.Context) {
	for looks := 0; ; looks++ {
		for number, processes := range c.jobsNow() {
			if len(processes) > 1 {
				c.t.Errorf("after %v, job %s runs %d times", time.Since(c.start), number,
					len(processes))
			}
		}
		select {
		case <-ctx.Done():
			c.t.Logf("looked %d times", looks)
			return
		case <-time.After(10 * time.Millisecond):
		}
	}
}

// ---- The trouble

func (c *chaos) count(fault string) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	c.faults[fault]++
}

func (c *chaos) setNetwork(machine int, state string) {
	path := filepath.Join(c.homes, "m"+strconv.Itoa(machine), "network")
	os.WriteFile(path+".new", []byte(state), 0o600)
	os.Rename(path+".new", path)
}

// workersOf returns the process of the worker of a machine, if it runs.
func (c *chaos) workerOf(machine int) (pid int) {
	link := filepath.Join(c.homes, "m"+strconv.Itoa(machine), "cache")
	locks, _ := filepath.Glob(filepath.Join(link, "ultravm/*/lease"))
	for _, p := range allProcesses() {
		if len(locks) > 0 && strings.Contains(argumentsOf(p.pid), " leash "+locks[0]) {
			return p.parent
		}
	}
	return 0
}

func (c *chaos) causeTrouble(machine int) {
	pause := time.Duration(rand.IntN(6000)) * time.Millisecond // up to twice the lease
	switch choice := rand.IntN(10); choice {
	case 0, 1, 2, 3, 4:
		state := []string{networkCut, networkHole, networkHoleIn, networkHoleOut,
			networkCut}[choice]
		c.count("network " + state)
		c.setNetwork(machine, state)
		time.Sleep(pause)
		c.setNetwork(machine, networkGood)
	case 5, 6:
		if pid := c.workerOf(machine); pid > 1 {
			c.count("worker killed")
			syscall.Kill(pid, syscall.SIGKILL)
		}
	case 7:
		if pid := c.workerOf(machine); pid > 1 {
			c.count("worker hangs")
			syscall.Kill(pid, syscall.SIGSTOP)
			time.Sleep(pause)
			syscall.Kill(pid, syscall.SIGCONT)
		}
	default:
		for _, processes := range c.jobsNow() { // in random order
			c.count("VM killed")
			syscall.Kill(processes[0], syscall.SIGKILL)
			break
		}
	}
}

// coordinate runs ultravm until it is done. Until the deadline, it is killed now and then.
func (c *chaos) coordinate(ctx context.Context, arguments []string) {
	for run := 0; ; run++ {
		command := ultravm(arguments...)
		complaints := &lastWords{}
		command.Stderr = complaints
		if err := command.Start(); err != nil {
			c.t.Fatal(err)
		}
		ended := make(chan error, 1)
		go func() { ended <- command.Wait() }()
		var killing <-chan time.Time
		if ctx.Err() == nil {
			killing = time.After(time.Second + time.Duration(rand.IntN(5000))*time.Millisecond)
		}
		select {
		case err := <-ended:
			if err != nil {
				c.t.Errorf("run %d of ultravm: %v, %s", run, err, complaints)
			}
			return
		case <-killing:
			c.count("coordinator killed")
			command.Process.Kill()
			<-ended
		case <-time.After(3 * time.Minute):
			command.Process.Kill()
			c.t.Fatalf("still not done, long after the last fault: %s", complaints)
		}
		arguments = []string{"resume", c.results}
	}
}

func (c *chaos) checkResults() {
	expectCounts(c.t, show(c.t, c.results), map[jobState]int{succeeded: chaosJobs})
	text, err := os.ReadFile(filepath.Join(c.results, recordFile))
	if err != nil {
		c.t.Fatal(err)
	}
	ends := map[job]int{}
	for _, e := range parseEvents(text) {
		if e.State != running {
			ends[e.Job]++
		}
	}
	for number := 1; number <= chaosJobs; number++ {
		directory := filepath.Join(c.results, fmt.Sprintf("%04d", number))
		expectContent(c.t, fmt.Sprintf("job %d has input", number), directory, "out")
		expectContent(c.t, strconv.Itoa(number), directory, "files/number")
		if ends[job(number)] != 1 {
			c.t.Errorf("job %d ended %d times", number, ends[job(number)])
		}
	}
}

func startChaos(t *testing.T) *chaos {
	needVMs(t)
	directory := t.TempDir()
	c := &chaos{t: t, homes: filepath.Join(directory, "h"), start: time.Now(),
		results: filepath.Join(directory, "results"), faults: map[string]int{}}
	c.mark = "MARK=" + filepath.Base(directory) + strconv.Itoa(os.Getpid())
	for machine := range chaosMachines {
		home := filepath.Join(c.homes, "m"+strconv.Itoa(machine))
		if err := os.MkdirAll(home, 0o700); err != nil {
			t.Fatal(err)
		}
	}
	program := filepath.Join(directory, "ssh")
	script := fmt.Sprintf("#!/bin/sh\n%s=1 exec '%s' \"$@\"\n", beSSH, os.Args[0])
	if err := os.WriteFile(program, []byte(script), 0o700); err != nil {
		t.Fatal(err)
	}
	t.Setenv(sshVariable, program)
	t.Setenv(chaosHomes, c.homes)
	return c
}

func TestChaos(t *testing.T) {
	c := startChaos(t)
	input := t.TempDir()
	os.WriteFile(filepath.Join(input, "text"), []byte("has input"), 0o600)
	var names []string
	for machine := range chaosMachines {
		names = append(names, "m"+strconv.Itoa(machine))
	}
	script := `mkdir /out; echo {} >/out/number; sleep $(({} % 3)).$(({} % 10))
		echo job {} $(cat text)`
	arguments := []string{"run", "--count", strconv.Itoa(chaosJobs), "--results", c.results,
		"--on", strings.Join(names, ","), "--lease", strconv.Itoa(chaosLease), "--tries", "1000",
		"-j", "4", "-e", c.mark, "-i", input, "-o", "/out", "test", "--", "sh", "-c", script}

	observing, stopObserving := context.WithCancel(context.Background())
	trouble, stopTrouble := context.WithTimeout(context.Background(), *chaosTime)
	defer stopTrouble()
	var helpers, troubles sync.WaitGroup
	helpers.Add(1)
	go func() { defer helpers.Done(); c.observe(observing) }()
	for machine := range chaosMachines {
		troubles.Add(1)
		go func() {
			defer troubles.Done()
			for trouble.Err() == nil {
				time.Sleep(time.Duration(rand.IntN(3000)) * time.Millisecond)
				c.causeTrouble(machine)
			}
		}()
	}
	c.coordinate(trouble, arguments)
	took := time.Since(c.start)
	stopTrouble()
	troubles.Wait()
	c.checkResults()
	waitUntil(t, "all workers and VMs are gone", func() bool {
		left, _ := filepath.Glob(filepath.Join(c.homes, "*/cache/ultravm/*"))
		return len(c.jobsNow()) == 0 && len(left) == 0
	})
	stopObserving()
	helpers.Wait()
	faults, _ := json.Marshal(c.faults)
	t.Logf("%d jobs took %v, with %s", chaosJobs, took.Round(time.Second), faults)
}

func TestHangingWorker(t *testing.T) {
	c := startChaos(t)
	arguments := []string{"run", "--count", "5", "--results", c.results, "--on", "m0,m1", "-j", "4",
		"--lease", "1", "-e", c.mark, "test", "--", "sleep", "5"}
	observing, stopObserving := context.WithCancel(context.Background())
	var observer sync.WaitGroup
	observer.Add(1)
	go func() { defer observer.Done(); c.observe(observing) }()
	swarm := ultravm(arguments...)
	if err := swarm.Start(); err != nil {
		t.Fatal(err)
	}
	waitUntil(t, "all jobs are running", func() bool { return len(c.jobsNow()) == 5 })
	// The one with most of the jobs, so that the other one has room for some of them
	pid := c.workerOf(0)
	if other := c.workerOf(1); len(childrenOf(other, "fvm")) > len(childrenOf(pid, "fvm")) {
		pid = other
	}
	syscall.Kill(pid, syscall.SIGSTOP)
	time.Sleep(4 * time.Second)
	syscall.Kill(pid, syscall.SIGCONT)
	if err := swarm.Wait(); err != nil {
		t.Error(err)
	}
	stopObserving()
	observer.Wait()
	expectCounts(t, show(t, c.results), map[jobState]int{succeeded: 5})
}
