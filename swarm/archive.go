// SPDX-License-Identifier: GPL-2.0-only
// Archives with what goes to other machines and what comes back.

package main

import (
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

const incomingPrefix = "incoming-" // directories for results that are not complete yet

func sha256Of(path string) (string, error) {
	file, err := os.Open(path)
	if err != nil {
		return "", err
	}
	defer file.Close()
	sum := sha256.New()
	if _, err := io.Copy(sum, file); err != nil {
		return "", err
	}
	return hex.EncodeToString(sum.Sum(nil)), nil
}

func runTar(arguments ...string) error {
	command := exec.Command("tar", arguments...)
	if output, err := command.CombinedOutput(); err != nil {
		return fmt.Errorf("tar failed: %w: %s", err, strings.TrimSpace(string(output)))
	}
	return nil
}

func packArchive(directory, archive string, options ...string) error {
	return runTar(append(options, "-C", directory, "-cf", archive, ".")...)
}

// unpackArchive must get an empty directory of its own. The archive may contain anything, because
// what is in there comes from a VM: with nothing to overwrite, it cannot get out of there.
func unpackArchive(archive, directory string) error {
	return runTar("-C", directory, "--no-same-owner", "--no-same-permissions",
		"--delay-directory-restore", "--no-overwrite-dir", "-xf", archive)
}

// inputArchive has the directory from -i. It is kept with the results, so that all jobs get the
// same, also after a resume.
type inputArchive struct {
	path   string
	size   int64
	sha256 string
}

func (s *swarm) packInput() (inputArchive, error) {
	if s.Input == "" {
		return inputArchive{}, nil
	}
	if strings.Contains(s.Input, inputMark) {
		return inputArchive{}, errors.New("with --on, all jobs get the same directory from -i. " +
			"Name the one above, and use {} in the command")
	}
	archive := inputArchive{path: filepath.Join(s.directory, "input.tar")}
	if _, err := os.Stat(archive.path); err != nil {
		// Without images and results of swarms, as fvm does it
		options := []string{"--exclude=./.fvm", "--exclude-tag-all=" + lockFile}
		unfinished := archive.path + ".new"
		if err := packArchive(s.Input, unfinished, options...); err != nil {
			return archive, err
		}
		if err := os.Rename(unfinished, archive.path); err != nil {
			return archive, err
		}
	}
	info, err := os.Stat(archive.path)
	if err != nil {
		return archive, err
	}
	archive.size = info.Size()
	archive.sha256, err = sha256Of(archive.path)
	return archive, err
}

func (a inputArchive) read(offset int64) ([]byte, error) {
	file, err := os.Open(a.path)
	if err != nil {
		return nil, err
	}
	defer file.Close()
	data := make([]byte, chunkSize)
	count, err := file.ReadAt(data, offset)
	if errors.Is(err, io.EOF) && count > 0 {
		err = nil
	}
	return data[:count], err
}
