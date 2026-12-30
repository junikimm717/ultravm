// SPDX-License-Identifier: GPL-2.0-only
// Turns our own installation back into a release, which can be installed on other machines.

package main

import (
	"archive/tar"
	"bytes"
	"compress/gzip"
	"crypto/sha256"
	"encoding/hex"
	"errors"
	"fmt"
	"io/fs"
	"os"
	"path/filepath"
	"slices"
	"strings"
)

// The installer writes it, and it depends on where that was.
const profileFile = "apparmor-profile"

// What release/install.sh does not take from lib/ in the release
var outsideLib = []string{"LICENSE", "README.md", "docs", "images", "install.sh"}

func ourInstallation() (string, error) {
	program, err := os.Executable()
	if err == nil {
		program, err = filepath.EvalSymlinks(program)
	}
	if err != nil {
		return "", err
	}
	directory := filepath.Dir(program)
	if _, err := os.Stat(filepath.Join(directory, "install.sh")); err != nil {
		return "", fmt.Errorf("setup copies an installed fvm, but %s is not in one. "+
			"Install it first, with install.sh or make install", program)
	}
	return directory, nil
}

// installedFiles returns their paths in the order of checksumOf.
func installedFiles(directory string) ([]string, error) {
	var files []string
	err := fs.WalkDir(os.DirFS(directory), ".", func(path string, entry fs.DirEntry,
		err error) error {
		if err == nil && entry.Type().IsRegular() && path != profileFile {
			files = append(files, path)
		}
		return err
	})
	slices.Sort(files)
	return files, err
}

// checksumOf does the same as print_checksum() in setup.sh.
func checksumOf(directory string) (string, error) {
	files, err := installedFiles(directory)
	if err != nil {
		return "", err
	}
	sum := sha256.New()
	for _, path := range files {
		content, err := sha256Of(filepath.Join(directory, path))
		if err != nil {
			return "", err
		}
		fmt.Fprintf(sum, "%s  ./%s\n", content, path)
	}
	return hex.EncodeToString(sum.Sum(nil)), nil
}

func packRelease(directory string) ([]byte, error) {
	files, err := installedFiles(directory)
	if err != nil {
		return nil, err
	}
	var packed, checksums bytes.Buffer
	compressor := gzip.NewWriter(&packed)
	archive := tar.NewWriter(compressor)
	for _, path := range files {
		content, err := os.ReadFile(filepath.Join(directory, path))
		if err != nil {
			return nil, err
		}
		info, err := os.Stat(filepath.Join(directory, path))
		if err != nil {
			return nil, err
		}
		top, _, _ := strings.Cut(path, "/")
		if !slices.Contains(outsideLib, top) {
			path = "lib/" + path
		}
		fmt.Fprintf(&checksums, "%x  %s\n", sha256.Sum256(content), path)
		if err := addFile(archive, path, info.Mode(), content); err != nil {
			return nil, err
		}
	}
	err = errors.Join(addFile(archive, "SHA256SUMS", 0o644, checksums.Bytes()), archive.Close(),
		compressor.Close())
	return packed.Bytes(), err
}

func addFile(archive *tar.Writer, path string, mode fs.FileMode, content []byte) error {
	header := &tar.Header{Name: path, Mode: int64(mode.Perm()), Size: int64(len(content))}
	if err := archive.WriteHeader(header); err != nil {
		return err
	}
	_, err := archive.Write(content)
	return err
}
