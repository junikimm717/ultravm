// SPDX-License-Identifier: GPL-2.0-only
// Tests of ultravm with real VMs. They need /dev/kvm, and the programs in build/.

package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"testing"
	"time"
)

const beUltravm = "ULTRAVM_TEST_IS_PROGRAM" // then this test program is ultravm itself

func TestMain(m *testing.M) {
	if os.Getenv(beSSH) != "" {
		playSSH()
	}
	if os.Getenv(beUltravm) != "" {
		main()
		return
	}
	os.Exit(m.Run())
}

var prepared = sync.OnceValue(prepare)

// needVMs is for tests that start some.
func needVMs(t *testing.T) {
	t.Helper()
	if err := prepared(); err != nil {
		t.Fatal("cannot prepare the image: ", err)
	}
}

func prepare() error {
	repository, err := filepath.Abs("..")
	if err != nil {
		return err
	}
	os.Setenv("PATH", filepath.Join(repository, "build")+":"+os.Getenv("PATH"))
	os.Setenv("FVM_HOME", filepath.Join(repository, "build/test-home"))
	// The limits of the user must not hold us up
	settings, err := os.MkdirTemp("", "ultravm-test")
	if err != nil {
		return err
	}
	os.Setenv("XDG_CONFIG_HOME", settings)
	if _, err := os.Stat(filepath.Join(os.Getenv("FVM_HOME"), "images/test.ext4")); err == nil {
		return nil
	}
	build := exec.Command("fvm", "image", "build", "test", filepath.Join(repository, "images/test"))
	build.Stderr = os.Stderr
	return build.Run()
}

func ultravm(arguments ...string) *exec.Cmd {
	command := exec.Command(os.Args[0], arguments...)
	command.Env = append(os.Environ(), beUltravm+"=1", "GORACE=atexit_sleep_ms=0")
	command.Stderr = os.Stderr
	return command
}

func expectStatus(t *testing.T, wanted int, arguments ...string) string {
	t.Helper()
	output, err := ultravm(arguments...).Output()
	status := 0
	var exit *exec.ExitError
	if errors.As(err, &exit) {
		status = exit.ExitCode()
	} else if err != nil {
		t.Fatal(err)
	}
	if status != wanted {
		t.Fatalf("ultravm %v ended with %d instead of %d: %s", arguments, status, wanted, output)
	}
	return string(output)
}

func show(t *testing.T, results string) summary {
	t.Helper()
	var s summary
	text := expectStatus(t, allSucceeded, "show", "--json", results)
	if err := json.Unmarshal([]byte(text), &s); err != nil {
		t.Fatal(err)
	}
	return s
}

func expectContent(t *testing.T, wanted string, path ...string) {
	t.Helper()
	content, err := os.ReadFile(filepath.Join(path...))
	if err != nil || strings.TrimSpace(string(content)) != wanted {
		t.Errorf("%s has %q instead of %q (%v)", filepath.Join(path...), content, wanted, err)
	}
}

func expectCounts(t *testing.T, s summary, wanted map[jobState]int) {
	t.Helper()
	if fmt.Sprint(s.Counts) != fmt.Sprint(wanted) {
		t.Errorf("the counts are %v instead of %v", s.Counts, wanted)
	}
}

// childrenOf returns the processes that this one has started, if they have that name.
func childrenOf(pid int, name string) []int {
	var children []int
	processes, _ := filepath.Glob("/proc/[0-9]*/stat")
	for _, path := range processes {
		stat, _ := os.ReadFile(path) // may have ended
		var child, parent int
		var command, state string
		fmt.Sscanf(string(stat), "%d %s %s %d", &child, &command, &state, &parent)
		if parent == pid && command == "("+name+")" {
			children = append(children, child)
		}
	}
	return children
}

func vmsOf(swarm *exec.Cmd) []int {
	var vms []int
	for _, fvm := range childrenOf(swarm.Process.Pid, "fvm") {
		vms = append(vms, childrenOf(fvm, "fastvm")...)
	}
	return vms
}

func areGone(processes []int) bool {
	for _, pid := range processes {
		if name, err := os.ReadFile(fmt.Sprintf("/proc/%d/comm", pid)); err == nil &&
			string(name) == "fastvm\n" {
			return false
		}
	}
	return true
}

func waitUntil(t *testing.T, what string, condition func() bool) {
	t.Helper()
	for deadline := time.Now().Add(10 * time.Second); !condition(); {
		if time.Now().After(deadline) {
			t.Fatalf("still not true after 10 s: %s", what)
		}
		time.Sleep(10 * time.Millisecond)
	}
}

func TestResultsOfEachJob(t *testing.T) {
	needVMs(t)
	directory := t.TempDir()
	for _, idea := range []string{"good", "bad idea"} {
		path := filepath.Join(directory, idea)
		if err := os.Mkdir(path, 0o755); err != nil {
			t.Fatal(err)
		}
		if err := os.WriteFile(filepath.Join(path, "name"), []byte("a "+idea), 0o644); err != nil {
			t.Fatal(err)
		}
	}
	inputs := filepath.Join(directory, "inputs")
	os.WriteFile(inputs, []byte("good\n\nbad idea\n"), 0o644)
	results := filepath.Join(directory, "new/results")
	script := `cat name; echo "$0 $ULTRAVM_JOB $ULTRAVM_INPUT $EXTRA" >&2
		mkdir /out; cp name /out; [ "$ULTRAVM_INPUT" = good ]`
	expectStatus(t, someDidNot, "run", "--each", inputs, "--results", results, "-e", "EXTRA=more",
		"-i", filepath.Join(directory, "{}"), "-o", "/out",
		"test", "--", "sh", "-c", script, "<{}>")
	s := show(t, results)
	expectCounts(t, s, map[jobState]int{succeeded: 1, failedState: 1})
	expectContent(t, "a good", results, "0001/out")
	expectContent(t, "<good> 1 good more", results, "0001/err")
	expectContent(t, "a good", results, "0001/files/name")
	expectContent(t, "a bad idea", results, "0002/files/name")
	if e := s.Jobs[1]; e.Input != "bad idea" || e.Exit == nil || *e.Exit != 1 {
		t.Errorf("the second job is recorded as %+v", e)
	}
	again := []string{"run", "--count", "1", "--results", results, "test", "--", "true"}
	expectStatus(t, ultravmFailed, again...)
}

func TestResultsBelowTheInput(t *testing.T) {
	needVMs(t)
	directory := t.TempDir()
	os.WriteFile(filepath.Join(directory, "input"), []byte("x"), 0o644)
	for _, name := range []string{"first", "second"} {
		results := filepath.Join(directory, name)
		// Many, because the trouble is with files that change while they are copied
		expectStatus(t, allSucceeded, "run", "--count", "100", "--results", results,
			"-i", directory, "test", "--", "sh", "-c", `[ "$(ls)" = input ] && seq 9999`)
	}
	// But who names one of them wants it
	expectStatus(t, allSucceeded, "run", "--count", "1", "--results",
		filepath.Join(directory, "third"), "-i", filepath.Join(directory, "first"),
		"test", "--", "test", "-e", "0100/out")
}

func TestLimits(t *testing.T) {
	needVMs(t)
	results := filepath.Join(t.TempDir(), "results")
	script := `case {} in
		1) sleep 60 ;;
		2) yes ;;
		3) yes | head -c 3M ;;
		4) echo b >/proc/sysrq-trigger; sleep 60 ;;
		esac`
	expectStatus(t, someDidNot, "run", "--count", "5", "--results", results, "-t", "1",
		"--max-output", "2", "test", "--", "sh", "-c", script)
	var states []jobState
	for _, e := range show(t, results).Jobs {
		states = append(states, e.State)
	}
	wanted := []jobState{timedOut, timedOut, succeeded, couldNotRun, succeeded}
	if fmt.Sprint(states) != fmt.Sprint(wanted) {
		t.Errorf("the jobs %v instead of %v", states, wanted)
	}
	for _, name := range []string{"0002/out", "0003/out"} {
		if info, err := os.Stat(filepath.Join(results, name)); err != nil || info.Size() != 2<<20 {
			t.Errorf("%s does not have 2 MiB: %v, %v", name, info, err)
		}
	}
}

// startSleepers returns a swarm in which one job has ended, three run, and two wait.
func startSleepers(t *testing.T) (swarm *exec.Cmd, results string, vms []int) {
	t.Helper()
	needVMs(t)
	results = filepath.Join(t.TempDir(), "results")
	swarm = ultravm("run", "--count", "6", "-j", "3", "--results", results, "-i", ".", "test", "--",
		"sh", "-c", "echo x >> /root/x; cat /root/x; [ {} = 1 ] || [ -e again ] || sleep 60")
	if err := swarm.Start(); err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { swarm.Process.Kill(); swarm.Wait() })
	waitUntil(t, "three jobs are running", func() bool {
		_, err := os.Stat(filepath.Join(results, recordFile))
		vms = vmsOf(swarm)
		return err == nil && show(t, results).Counts[running] == 3 && len(vms) == 3
	})
	return swarm, results, vms
}

func TestNothingIsLeftBehind(t *testing.T) {
	ends := map[string]func(*exec.Cmd, string){
		"stop":      func(_ *exec.Cmd, results string) { expectStatus(t, 0, "stop", results) },
		"interrupt": func(swarm *exec.Cmd, _ string) { swarm.Process.Signal(syscall.SIGINT) },
		"kill -9":   func(swarm *exec.Cmd, _ string) { swarm.Process.Kill() },
	}
	for name, end := range ends {
		t.Run(name, func(t *testing.T) {
			swarm, results, vms := startSleepers(t)
			end(swarm, results)
			swarm.Wait()
			waitUntil(t, "all VMs are gone", func() bool { return areGone(vms) })
			s := show(t, results)
			expectCounts(t, s, map[jobState]int{succeeded: 1, interrupted: 3, waiting: 2})
			if s.Running {
				t.Error("it is shown as running")
			}
			expectStatus(t, ultravmFailed, "stop", results)
		})
	}
}

func TestResume(t *testing.T) {
	swarm, results, _ := startSleepers(t)
	expectStatus(t, ultravmFailed, "resume", results) // is still running
	swarm.Process.Kill()
	swarm.Wait()
	// As if it had been killed in the middle of a line
	record, err := os.OpenFile(filepath.Join(results, recordFile), os.O_APPEND|os.O_WRONLY, 0)
	if err != nil {
		t.Fatal(err)
	}
	record.WriteString(`{"job": 2, "sta`)
	record.Close()
	kept := filepath.Join(results, "0001/kept")
	os.WriteFile(kept, nil, 0o600)

	plan := filepath.Join(results, planFile)
	text, _ := os.ReadFile(plan)
	os.WriteFile(plan, []byte(strings.Replace(string(text), "[ -e again ]", "true", 1)), 0o600)
	expectStatus(t, allSucceeded, "resume", results)
	expectCounts(t, show(t, results), map[jobState]int{succeeded: 6})
	expectContent(t, "x", results, "0002/out")
	if _, err := os.Stat(kept); err != nil {
		t.Error("the first job had succeeded, but was run again")
	}
}

func TestMistakesStartNothing(t *testing.T) {
	needVMs(t)
	results := filepath.Join(t.TempDir(), "results")
	for _, arguments := range [][]string{
		{"test", "--", "true"},
		{"--count", "2", "--each", "x", "test", "--", "true"},
		{"--count", "2", "test"},
		{"--count", "2", "nosuchimage", "--", "true"},
		{"--count", "2", "-e", "NAME", "test", "--", "true"},
	} {
		run := append([]string{"run", "--results", results}, arguments...)
		expectStatus(t, ultravmFailed, run...)
	}
	if _, err := os.Stat(results); err == nil {
		t.Error("there is a directory for the results")
	}
}

func TestControlCodesAreNotShown(t *testing.T) {
	if got := printable("a\x1b[2Jb\u009bc\u202ed\xff", 30); got != "a?[2Jb?c?d?" {
		t.Errorf("got %q", got)
	}
	if got := printable("12345", 4); got != "123…" {
		t.Errorf("got %q", got)
	}
}
