// SPDX-License-Identifier: GPL-2.0-only
// This file finds the programs of fvm, and gets the image for the visitors ready.

package main

import (
	"errors"
	"fmt"
	"log"
	"os"
	"os/exec"
	"path/filepath"
	"runtime"
	"strconv"
	"strings"
)

// An installation is a directory with fvm and the programs it needs.
type installation struct {
	directory string
}

var neededPrograms = []string{"fvm", "fastvm", "vmlinux", "fvm-image"}

// Where the programs are inside of: themselves, an unpacked release, a --prefix, the repository.
var programDirectories = []string{".", "lib", "lib/fvm", "build"}

func (i installation) fvm() string { return filepath.Join(i.directory, "fvm") }

func missingPrograms(directory string) []string {
	var missing []string
	for _, name := range neededPrograms {
		if info, err := os.Stat(filepath.Join(directory, name)); err != nil || info.IsDir() {
			missing = append(missing, name)
		}
	}
	return missing
}

func findProgramsIn(directory string) (installation, bool) {
	for _, sub := range programDirectories {
		candidate := filepath.Join(directory, sub)
		if len(missingPrograms(candidate)) == 0 {
			if absolute, err := filepath.Abs(candidate); err == nil {
				return installation{absolute}, true
			}
		}
	}
	return installation{}, false
}

// During development, "go run" puts the program into a temporary directory. But then the compiler
// notes the path of this file, and the repository is above that. The Makefile builds with
// -trimpath, which leaves the path out: a finished program knows nothing about where it was built.
func repository() (string, bool) {
	_, source, _, ok := runtime.Caller(0)
	if !ok || !filepath.IsAbs(source) {
		return "", false
	}
	for directory := filepath.Dir(source); directory != "/"; directory = filepath.Dir(directory) {
		if _, err := os.Stat(filepath.Join(directory, "src/vmm")); err == nil {
			return directory, true
		}
	}
	return "", false
}

func searchedDirectories() []string {
	var directories []string
	if program, err := os.Executable(); err == nil {
		if resolved, err := filepath.EvalSymlinks(program); err == nil {
			program = resolved
		}
		here := filepath.Dir(program)
		releases, _ := filepath.Glob(filepath.Join(here, "fvm-*-x86_64"))
		directories = append(directories, here)
		for i := len(releases) - 1; i >= 0; i-- { // the last one has the highest version
			directories = append(directories, releases[i])
		}
	}
	if directory, ok := repository(); ok {
		directories = append(directories, directory)
	}
	if home, err := os.UserHomeDir(); err == nil {
		directories = append(directories, filepath.Join(home, ".local"))
	}
	if program, err := exec.LookPath("fvm"); err == nil {
		if resolved, err := filepath.EvalSymlinks(program); err == nil {
			directories = append(directories, filepath.Dir(resolved))
		}
	}
	return directories
}

// If the user has named a directory, only that will do.
func findInstallation(named string) (installation, error) {
	if named != "" {
		if found, ok := findProgramsIn(named); ok {
			return found, nil
		}
		return installation{}, fmt.Errorf("%s does not have the programs of fvm (%s), and neither "+
			"do its subdirectories lib, lib/fvm and build. It should be an unpacked release, or "+
			"the repository after running make", named, strings.Join(neededPrograms, ", "))
	}
	searched := searchedDirectories()
	for _, directory := range searched {
		if found, ok := findProgramsIn(directory); ok {
			return found, nil
		}
	}
	if directory, ok := repository(); ok {
		return installation{}, fmt.Errorf("the programs of fvm are not built yet: run make in %s",
			directory)
	}
	return installation{}, fmt.Errorf("cannot find fvm. Unpack its release "+
		"(fvm-...-x86_64.tar.zst) next to this program, or say where it is with -vm-dir. "+
		"Searched in:\n  %s", strings.Join(searched, "\n  "))
}

func (i installation) hasImage(name string) (bool, error) {
	list, err := exec.Command(i.fvm(), "image", "ls").Output()
	if err != nil {
		return false, fmt.Errorf("cannot list the images: %w", explain(err))
	}
	for line := range strings.Lines(string(list)) {
		if found, _, _ := strings.Cut(line, "\t"); found == name {
			return true, nil
		}
	}
	return false, nil
}

// nearby looks for a file that belongs to the installation: next to the programs, or in the top
// directory of the release or repository.
func (i installation) nearby(path string) (string, bool) {
	for _, directory := range []string{i.directory, filepath.Dir(i.directory)} {
		candidate := filepath.Join(directory, path)
		if _, err := os.Stat(candidate); err == nil {
			return candidate, true
		}
	}
	return "", false
}

// prepareImage imports or builds the image if there is none of that name.
func (i installation) prepareImage(name, file string) error {
	exists, err := i.hasImage(name)
	if err != nil || exists {
		return err
	}
	if file == "" {
		file, _ = i.nearby(name + ".fvmimg")
	}
	if file != "" {
		log.Printf("importing the image %s from %s", name, file)
		return i.runVisibly("image", "import", name, file)
	}
	recipe, ok := i.nearby(filepath.Join("images", name))
	if !ok {
		return fmt.Errorf("there is no image %s, and nothing to make it from. Name an exported "+
			"image with -image-file, or an existing one with -image (see fvm image ls)", name)
	}
	log.Printf("building the image %s, once. This downloads packages and takes some minutes", name)
	return i.runVisibly("image", "build", name, recipe)
}

func (i installation) runVisibly(arguments ...string) error {
	command := exec.Command(i.fvm(), arguments...)
	command.Stdout, command.Stderr = os.Stderr, os.Stderr
	if err := command.Run(); err != nil {
		return fmt.Errorf("fvm %s failed, see above", strings.Join(arguments[:2], " "))
	}
	return nil
}

// tryImage starts a VM, so that problems show now and not when somebody visits. It also makes the
// snapshot if that is missing. Returns how much memory the VM has, in MiB.
func (i installation) tryImage(name string) (int, error) {
	command := exec.Command(i.fvm(), "run", "-W", "60", "-t", "60", name, "--",
		"cat", "/proc/meminfo")
	output, err := command.Output()
	if err != nil {
		return 0, fmt.Errorf("cannot start a VM: %w", explain(err))
	}
	return memoryField(string(output), "MemTotal")
}

// explain adds what the program wrote to stderr.
func explain(err error) error {
	var exit *exec.ExitError
	if errors.As(err, &exit) && len(exit.Stderr) > 0 {
		return errors.New(strings.TrimSpace(string(exit.Stderr)))
	}
	return err
}

// memoryField reads a line of /proc/meminfo, and returns MiB.
func memoryField(meminfo, name string) (int, error) {
	for line := range strings.Lines(meminfo) {
		if value, ok := strings.CutPrefix(line, name+":"); ok {
			number := strings.TrimSuffix(strings.TrimSpace(value), " kB")
			kib, err := strconv.Atoi(number)
			return kib >> 10, err
		}
	}
	return 0, fmt.Errorf("no %s in /proc/meminfo", name)
}

func availableMiB() int {
	meminfo, err := os.ReadFile("/proc/meminfo")
	if err != nil {
		return 0
	}
	available, _ := memoryField(string(meminfo), "MemAvailable")
	return available
}
