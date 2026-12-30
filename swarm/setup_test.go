// SPDX-License-Identifier: GPL-2.0-only
// Tests of "ultravm setup". Each machine is another home directory, and a shell script plays ssh.

package main

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
	"syscall"
	"testing"
)

const setupSSH = `#!/bin/sh
[ -d "%[1]s/$1" ] || { echo "test: connection refused" >&2; exit 255; }
unset FVM_HOME XDG_CACHE_HOME XDG_CONFIG_HOME XDG_DATA_HOME
export HOME="%[1]s/$1" PATH=/usr/bin:/bin
cd && exec sh -c "$2"
`

type setupTest struct {
	t       *testing.T
	homes   string
	ultravm string // installed
}

func mustRun(t *testing.T, program string, arguments ...string) {
	t.Helper()
	if output, err := exec.Command(program, arguments...).CombinedOutput(); err != nil {
		t.Fatalf("%s %v: %v: %s", program, arguments, err, output)
	}
}

func startSetupTest(t *testing.T) *setupTest {
	needVMs(t)
	directory := t.TempDir()
	s := &setupTest{t: t, homes: filepath.Join(directory, "homes"),
		ultravm: filepath.Join(directory, "ours/lib/fvm/ultravm")}
	for _, machine := range []string{"a", "b"} {
		if err := os.MkdirAll(filepath.Join(s.homes, machine), 0o700); err != nil {
			t.Fatal(err)
		}
	}
	ssh := filepath.Join(directory, "ssh")
	if err := os.WriteFile(ssh, fmt.Appendf(nil, setupSSH, s.homes), 0o700); err != nil {
		t.Fatal(err)
	}
	t.Setenv(sshVariable, ssh)
	t.Setenv(beUltravm, "1") // also on the "machines"
	release := filepath.Join(directory, "release")
	mustRun(t, "../release/assemble.sh", "../build", release)
	mustRun(t, filepath.Join(release, "install.sh"), "--prefix="+filepath.Join(directory, "ours"))
	mustRun(t, "cp", "--remove-destination", os.Args[0], s.ultravm)
	return s
}

func (s *setupTest) expect(status int, arguments []string, parts ...string) string {
	s.t.Helper()
	command := exec.Command(s.ultravm, append([]string{"setup"}, arguments...)...)
	output, _ := command.CombinedOutput()
	if got := command.ProcessState.ExitCode(); got != status {
		s.t.Fatalf("setup %v ended with %d instead of %d: %s", arguments, got, status, output)
	}
	for _, part := range parts {
		if !strings.Contains(string(output), part) {
			s.t.Errorf("setup %v does not say %q: %s", arguments, part, output)
		}
	}
	return string(output)
}

func (s *setupTest) expectNothingCopied(output string) {
	s.t.Helper()
	if strings.Contains(output, "installed") || strings.Contains(output, "copying") {
		s.t.Errorf("setup copied something again: %s", output)
	}
}

func TestSetup(t *testing.T) {
	s := startSetupTest(t)
	both := []string{"a,b", "test"}
	s.expect(allSucceeded, both, "a: installed fvm", "b: installed fvm", "a: copying the image",
		"b: copying the image", "a: ready", "b: ready")
	s.expectNothingCopied(s.expect(allSucceeded, both, "a: ready", "b: ready"))

	results := filepath.Join(t.TempDir(), "results")
	mustRun(t, s.ultravm, "run", "--on", "a,b", "--count", "4", "--results", results, "test", "--",
		"true")
	expectCounts(t, show(t, results), map[jobState]int{succeeded: 4})

	output := s.expect(someDidNot, []string{"a,nobody", "test"}, "a: ready",
		"nobody: NOT READY: test: connection refused", "ssh nobody true")
	s.expectNothingCopied(output)

	s.checkOtherVersions(both)
}

// Somebody has made another image there, which must neither be used nor get lost.
func (s *setupTest) checkOtherVersions(both []string) {
	home := filepath.Join(s.homes, "b/.local/share/fvm")
	ours := strings.TrimSpace(readFile(s.t, filepath.Join(home, "names/test")))
	const other = "0123456789ab"
	for _, extension := range []string{".ext4", ".recipe"} {
		mustRun(s.t, "cp", "--sparse=always", filepath.Join(home, "images", ours+extension),
			filepath.Join(home, "images", other+extension))
	}
	mustRun(s.t, "sed", "-i", "s/^id = .*/id = "+other+"/",
		filepath.Join(home, "images", other+".recipe"))
	name := filepath.Join(home, "names/test")
	if err := os.WriteFile(name, []byte(other+"\n"), 0o600); err != nil {
		s.t.Fatal(err)
	}

	// Nothing says that ours is still there, but it is
	output := s.expect(allSucceeded, both, "b: test now means "+ours, "undo test", "b: ready")
	s.expectNothingCopied(output)
	expectContent(s.t, ours+" "+other, name)

	mustRun(s.t, "rm", "-f", filepath.Join(home, "images", ours+".ext4"))
	if err := os.WriteFile(name, []byte(other+"\n"), 0o600); err != nil {
		s.t.Fatal(err)
	}
	results := filepath.Join(s.t.TempDir(), "results")
	run := exec.Command(s.ultravm, "run", "--on", "b", "--count", "1", "--results", results, "test",
		"--", "true")
	text, err := run.CombinedOutput()
	if err == nil || !strings.Contains(string(text), "there is no image with the ID "+ours) {
		s.t.Errorf("a machine with another image: %v, %s", err, text)
	}
	s.expect(allSucceeded, both, "b: copying the image", "b: test now means "+ours)
	expectContent(s.t, ours+" "+other, name)
}

func readFile(t *testing.T, path string) string {
	t.Helper()
	text, err := os.ReadFile(path)
	if err != nil {
		t.Fatal(err)
	}
	return string(text)
}

func TestSetupLeavesRunningSwarmsAlone(t *testing.T) {
	s := startSetupTest(t)
	worker := filepath.Join(s.homes, "a/.cache/ultravm/0123456789abcdef")
	if err := os.MkdirAll(worker, 0o700); err != nil {
		t.Fatal(err)
	}
	lock, err := os.Create(filepath.Join(worker, lockFile))
	if err != nil {
		t.Fatal(err)
	}
	defer lock.Close()
	if err := syscall.Flock(int(lock.Fd()), syscall.LOCK_EX); err != nil {
		t.Fatal(err)
	}
	s.expect(someDidNot, []string{"a", "test"}, "a swarm is running there")
	if _, err := os.Stat(filepath.Join(s.homes, "a/.local")); err == nil {
		t.Error("setup has installed something")
	}
}

func TestSetupNeedsAnInstallation(t *testing.T) {
	needVMs(t)
	expectStatus(t, ultravmFailed, "setup", "a", "test")
}
