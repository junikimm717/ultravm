// SPDX-License-Identifier: GPL-2.0-only
// A swarm is its directory with results. This file has what is in there about the swarm itself.

package main

import (
	"bufio"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"strconv"
	"strings"
	"syscall"
	"time"
)

const (
	planFile = "swarm.json"
	// Locked by the ultravm that runs the jobs, and contains its process ID. fvm knows this name
	// and does not copy directories that have it: with -i ., the results may be in there.
	lockFile      = "ultravm.lock"
	inputMark     = "{}"
	defaultVMDir  = "/work"
	maxLineLength = 1 << 20
	stopTimeLimit = 20 * time.Second
)

// swarm says what to run. It is stored, so that the jobs can be run again.
type swarm struct {
	directory string // with the results

	Image       string   `json:"image"`
	ImageID     string   `json:"image_id,omitempty"` // which one the name meant at the start
	Command     []string `json:"command"`
	Inputs      []string `json:"inputs"` // one for each job
	WorkingDir  string   `json:"working_directory"`
	Input       string   `json:"copy_in,omitempty"`
	Output      string   `json:"copy_out,omitempty"`
	Directory   string   `json:"vm_directory,omitempty"`
	Network     string   `json:"network,omitempty"`
	Allowed     []string `json:"allowed_servers,omitempty"`
	DiskWrites  string   `json:"disk_writes_mib,omitempty"`
	Variables   []string `json:"variables,omitempty"`
	TimeLimit   float64  `json:"time_limit_seconds"`
	OutputLimit int64    `json:"output_limit_mib"`
	AtOnce      int      `json:"jobs_at_once"` // on each machine. 0: one for each processor
	Machines    []string `json:"machines,omitempty"`
	Lease       float64  `json:"lease_seconds,omitempty"`
	Tries       int      `json:"tries,omitempty"`
}

// job is a number, starting with 1.
type job int

func (s *swarm) input(j job) string { return s.Inputs[j-1] }

func (s *swarm) jobDirectory(j job) string {
	return filepath.Join(s.directory, fmt.Sprintf("%04d", j))
}

func readInputs(source io.Reader) ([]string, error) {
	var inputs []string
	lines := bufio.NewScanner(source)
	lines.Buffer(nil, maxLineLength)
	for lines.Scan() {
		if strings.TrimSpace(lines.Text()) != "" {
			inputs = append(inputs, lines.Text())
		}
	}
	return inputs, lines.Err()
}

func (s *swarm) readInputs(count int, each string, stdin io.Reader) error {
	var err error
	switch {
	case (count > 0) == (each != ""):
		return errors.New("either --count or --each is needed (for more: ultravm run --help)")
	case count > 0:
		for number := range count {
			s.Inputs = append(s.Inputs, strconv.Itoa(number+1))
		}
		return nil
	case each == "-":
		s.Inputs, err = readInputs(stdin)
	default:
		var file *os.File
		if file, err = os.Open(each); err == nil {
			s.Inputs, err = readInputs(file)
			file.Close()
		}
	}
	if err != nil {
		return fmt.Errorf("cannot read the inputs: %w", err)
	}
	if len(s.Inputs) == 0 {
		return fmt.Errorf("%s has no lines, so there is nothing to do", each)
	}
	return nil
}

// fillIn completes what the options have set, and checks it.
func (s *swarm) fillIn(count int, each string, stdin io.Reader) error {
	if s.Image == "" || len(s.Command) == 0 {
		return errors.New("an image and a command are needed (for more: ultravm run --help)")
	}
	if s.directory == "" {
		return errors.New("--results is needed, with a new directory")
	}
	if _, err := os.Lstat(s.directory); err == nil {
		return fmt.Errorf("%s already exists. To continue that swarm: ultravm resume %s",
			s.directory, s.directory)
	}
	if s.AtOnce < 0 || s.TimeLimit < 0 || s.OutputLimit < 0 {
		return errors.New("-j, -t and --max-output cannot be negative")
	}
	for _, variable := range s.Variables {
		if name, _, ok := strings.Cut(variable, "="); !ok || name == "" {
			return fmt.Errorf("-e needs NAME=VALUE, not %q", variable)
		}
	}
	if err := s.checkMachines(); err != nil {
		return err
	}
	if s.Input != "" && s.Directory == "" {
		s.Directory = defaultVMDir
	}
	if err := s.readInputs(count, each, stdin); err != nil {
		return err
	}
	return s.useAbsolutePaths()
}

// Because resume may be called from anywhere. The working directory also decides which images fvm
// finds, see "fvm init".
func (s *swarm) useAbsolutePaths() error {
	var err error
	if s.WorkingDir, err = os.Getwd(); err != nil {
		return err
	}
	if s.Input != "" && !filepath.IsAbs(s.Input) {
		s.Input = filepath.Join(s.WorkingDir, s.Input)
	}
	s.directory, err = filepath.Abs(s.directory)
	return err
}

// create makes the directory. Only for this user: variables and output can contain secrets.
func (s *swarm) create() error {
	if err := os.MkdirAll(filepath.Dir(s.directory), 0o777); err != nil {
		return err
	}
	if err := os.Mkdir(s.directory, 0o700); err != nil {
		return err
	}
	plan, err := json.MarshalIndent(s, "", "  ")
	if err != nil {
		return err
	}
	return os.WriteFile(filepath.Join(s.directory, planFile), append(plan, '\n'), 0o600)
}

func loadSwarm(directory string) (*swarm, error) {
	directory, err := filepath.Abs(directory)
	if err != nil {
		return nil, err
	}
	plan, err := os.ReadFile(filepath.Join(directory, planFile))
	if errors.Is(err, os.ErrNotExist) {
		return nil, fmt.Errorf("%s is not a directory with the results of a swarm", directory)
	}
	if err != nil {
		return nil, err
	}
	s := &swarm{directory: directory}
	if err := json.Unmarshal(plan, s); err != nil {
		return nil, fmt.Errorf("%s is damaged: %w", filepath.Join(directory, planFile), err)
	}
	return s, nil
}

// tryLock returns nil if another ultravm is running these jobs. The lock ends with its holder.
func (s *swarm) tryLock() (*os.File, error) {
	file, err := os.OpenFile(filepath.Join(s.directory, lockFile), os.O_RDWR|os.O_CREATE, 0o600)
	if err != nil {
		return nil, err
	}
	err = syscall.Flock(int(file.Fd()), syscall.LOCK_EX|syscall.LOCK_NB)
	if err == nil {
		return file, nil
	}
	file.Close()
	if errors.Is(err, syscall.EWOULDBLOCK) {
		return nil, nil
	}
	return nil, fmt.Errorf("cannot lock %s: %w", file.Name(), err)
}

func (s *swarm) lock() (*os.File, error) {
	file, err := s.tryLock()
	if err != nil {
		return nil, err
	}
	if file == nil {
		return nil, fmt.Errorf("%s is already running (to end it: ultravm stop %s)",
			s.directory, s.directory)
	}
	if err := file.Truncate(0); err != nil {
		return nil, err
	}
	_, err = file.WriteAt([]byte(strconv.Itoa(os.Getpid())), 0)
	return file, err
}

func (s *swarm) isRunning() (bool, error) {
	file, err := s.tryLock()
	if file != nil {
		file.Close()
	}
	return file == nil, err
}

func (s *swarm) stop() error {
	running, err := s.isRunning()
	if err != nil {
		return err
	}
	if !running {
		return fmt.Errorf("%s is not running", s.directory)
	}
	text, err := os.ReadFile(filepath.Join(s.directory, lockFile))
	if err != nil {
		return err
	}
	pid, err := strconv.Atoi(string(text))
	if err != nil || pid < 2 {
		return errors.New("the swarm has only just started, try again")
	}
	if err := syscall.Kill(pid, syscall.SIGTERM); err != nil {
		return fmt.Errorf("cannot stop process %d: %w", pid, err)
	}
	for deadline := time.Now().Add(stopTimeLimit); time.Now().Before(deadline); {
		if running, err = s.isRunning(); err != nil || !running {
			return err
		}
		time.Sleep(20 * time.Millisecond)
	}
	return fmt.Errorf("process %d does not end", pid)
}
