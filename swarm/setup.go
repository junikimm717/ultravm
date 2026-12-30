// SPDX-License-Identifier: GPL-2.0-only
// "ultravm setup" prepares other machines for jobs: it brings our own installation and an image to
// them over ssh, unless they have the same already, and starts a VM on each.

package main

import (
	"context"
	_ "embed"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"os/signal"
	"path/filepath"
	"runtime"
	"strings"
	"sync"
	"syscall"
)

const setupUsage = `usage: ultravm setup MACHINES IMAGE

Prepares machines for ultravm run --on, such as a,user@b. Needs ssh without a password. Installs our
version of fvm in ~/.local there, copies the image, and starts a VM to see that it works. Does only
what is missing, so it can be repeated at any time, for example after an update.

  ultravm setup alice@one,two,three dev

Exit status: 0 if all machines are ready, 1 if not, 125 if ultravm failed.

`

//go:embed setup.sh
var setupScript string

type exportedImage struct {
	path, sha256 string
}

// setup is what all machines have in common.
type setup struct {
	image, imageID string
	fvm            string
	checksum       string // of our installation
	version        string
	pack           func() ([]byte, error)
	export         func() (exportedImage, error)

	printing sync.Mutex
}

func setupCommand(arguments []string) (int, error) {
	flags := newFlags("setup", setupUsage)
	s := &setup{}
	if err := flags.Parse(arguments); err != nil {
		return ultravmFailed, err
	}
	if flags.NArg() != 2 {
		return ultravmFailed, errors.New("setup needs the machines and an image, such as: " +
			"ultravm setup one,two dev")
	}
	machines := strings.Split(flags.Arg(0), ",")
	s.image = flags.Arg(1)
	if err := checkNames(machines); err != nil {
		return ultravmFailed, err
	}
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	work, err := makeSetupDirectory()
	if err != nil {
		return ultravmFailed, err
	}
	defer os.RemoveAll(work)
	if err := s.lookAtOurs(ctx, work); err != nil {
		return ultravmFailed, err
	}
	if s.prepareAll(ctx, machines) < len(machines) {
		return someDidNot, nil
	}
	return allSucceeded, nil
}

func makeSetupDirectory() (string, error) {
	cache, err := os.UserCacheDir()
	if err != nil {
		return "", err
	}
	directory := filepath.Join(cache, "ultravm")
	if err := os.MkdirAll(directory, 0o700); err != nil {
		return "", err
	}
	return os.MkdirTemp(directory, "setup-")
}

func (s *setup) lookAtOurs(ctx context.Context, work string) error {
	directory, err := ourInstallation()
	if err != nil {
		return err
	}
	if s.checksum, err = checksumOf(directory); err != nil {
		return err
	}
	version, err := os.ReadFile(filepath.Join(directory, "VERSION"))
	if err != nil {
		return err
	}
	s.version = strings.TrimSpace(string(version))
	s.fvm = filepath.Join(directory, "fvm")
	if s.imageID, err = s.callFVM(ctx, "image", "id", s.image); err != nil {
		return err
	}
	// Only if a machine needs them, and only once
	s.pack = sync.OnceValues(func() ([]byte, error) { return packRelease(directory) })
	s.export = sync.OnceValues(func() (exportedImage, error) {
		s.say("packing the image " + s.image)
		path := filepath.Join(work, "image")
		output, err := s.callFVM(ctx, "image", "export", s.imageID, path)
		sha256, _, _ := strings.Cut(output, " ")
		return exportedImage{path, sha256}, err
	})
	return nil
}

func (s *setup) callFVM(ctx context.Context, arguments ...string) (string, error) {
	return outputOf(exec.CommandContext(ctx, s.fvm, arguments...))
}

func (s *setup) say(line string) {
	s.printing.Lock()
	defer s.printing.Unlock()
	fmt.Println(line)
}

// prepareAll returns how many are ready.
func (s *setup) prepareAll(ctx context.Context, machines []string) int {
	results := make(chan error)
	for _, machine := range machines {
		go func() {
			err := s.prepare(ctx, machine)
			if err != nil {
				s.say(fmt.Sprintf("%s: NOT READY: %v", machine, err))
			}
			results <- err
		}()
	}
	ready := 0
	for range machines {
		if <-results == nil {
			ready++
		}
	}
	return ready
}

func (s *setup) prepare(ctx context.Context, machine string) error {
	if machine == thisMachine {
		if err := tryImage(s.fvm, &swarm{Image: s.image}); err != nil {
			return err
		}
		s.say(fmt.Sprintf("%s: ready for %d jobs at once", machine, runtime.NumCPU()))
		return nil
	}
	if err := s.bringRelease(ctx, machine); err != nil {
		return err
	}
	missing, err := callSetupScript(ctx, machine, nil, "print_missing")
	if err != nil {
		return err
	}
	if missing != "" {
		s.say(machine + ":\n  " + strings.ReplaceAll(printableLines(missing), "\n", "\n  "))
	}
	if err := s.bringImage(ctx, machine); err != nil {
		return err
	}
	places, err := callSetupScript(ctx, machine, nil, "try_image", s.image)
	if err != nil {
		return fmt.Errorf("cannot start a VM: %w", err)
	}
	s.say(fmt.Sprintf("%s: ready for %s jobs at once", machine, printable(places, 10)))
	return nil
}

func (s *setup) bringRelease(ctx context.Context, machine string) error {
	theirs, err := callSetupScript(ctx, machine, nil, "print_checksum")
	if err != nil || theirs == s.checksum {
		return err
	}
	archive, err := s.pack()
	if err != nil {
		return err
	}
	input := strings.NewReader(string(archive))
	if _, err = callSetupScript(ctx, machine, input, "install_release"); err != nil {
		return fmt.Errorf("cannot install fvm: %w", err)
	}
	// Another one may come first in the PATH, or the copy may be damaged
	theirs, err = callSetupScript(ctx, machine, nil, "print_checksum")
	if err == nil && theirs != s.checksum {
		err = errors.New("the ultravm in ~/.local/bin is not the one that was just installed")
	}
	if err == nil {
		s.say(machine + ": installed fvm " + s.version)
	}
	return err
}

func (s *setup) bringImage(ctx context.Context, machine string) error {
	before, err := callSetupScript(ctx, machine, nil, "print_image_id", s.image)
	if err != nil || before == s.imageID {
		return err
	}
	// It may be there without this name, such as after "fvm image undo"
	named, err := callSetupScript(ctx, machine, nil, "name_image", s.imageID, s.image)
	if err == nil && named == "" {
		err = s.copyImage(ctx, machine)
	}
	if err != nil {
		return fmt.Errorf("cannot copy the image: %w", err)
	}
	if before != "" {
		s.say(fmt.Sprintf("%s: %s now means %s, as here. To go back to %s, run there: "+
			"fvm image undo %s", machine, s.image, s.imageID, printable(before, 20), s.image))
	}
	return nil
}

func (s *setup) copyImage(ctx context.Context, machine string) error {
	image, err := s.export()
	if err != nil {
		return err
	}
	file, err := os.Open(image.path)
	if err != nil {
		return err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	s.say(fmt.Sprintf("%s: copying the image %s, %d MB", machine, s.image, info.Size()/1e6))
	_, err = callSetupScript(ctx, machine, file, "import_image", s.image, image.sha256)
	return err
}

func callSetupScript(ctx context.Context, machine string, input io.Reader,
	call ...string) (string, error) {
	// Whatever shell the user has there, it only has to start this one
	remote := "exec bash -c " + quote(setupScript) + " setup.sh"
	for _, word := range call {
		remote += " " + quote(word)
	}
	command := commandOn(ctx, machine, remote)
	command.Stdin = input
	output, err := outputOf(command)
	var exit *exec.ExitError
	if errors.As(err, &exit) && exit.ExitCode() == sshFailed {
		return "", fmt.Errorf("%w. This has to work without a question: ssh %s true", err, machine)
	}
	return output, err
}

// outputOf returns what the program prints. If it fails, the error has its last words.
func outputOf(command *exec.Cmd) (string, error) {
	complaints := &lastWords{}
	command.Stderr = complaints
	output, err := command.Output()
	if err != nil && complaints.String() != "" {
		err = explainedError{complaints.String(), err}
	}
	return strings.TrimSpace(string(output)), err
}

type explainedError struct {
	explanation string
	cause       error
}

func (e explainedError) Error() string { return e.explanation }
func (e explainedError) Unwrap() error { return e.cause }

func quote(word string) string {
	return "'" + strings.ReplaceAll(word, "'", `'\''`) + "'"
}

func printableLines(text string) string {
	lines := strings.Split(text, "\n")
	for i, line := range lines {
		lines[i] = printable(strings.TrimSpace(line), 500)
	}
	return strings.Join(lines, "\n")
}
