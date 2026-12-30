// SPDX-License-Identifier: GPL-2.0-only
// Workers on other machines: starting them over ssh, and connecting to them.
//
// "ssh MACHINE ultravm connect SWARM" passes its input and output on to a worker, and starts one if
// there is none. The worker is a process of its own. So it survives the end of the connection, and
// the next one finds it again. No machine has to accept connections other than those of ssh.

package main

import (
	"context"
	"crypto/rand"
	"encoding/hex"
	"errors"
	"fmt"
	"io"
	"net"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strconv"
	"strings"
	"sync"
	"syscall"
	"time"
	"unsafe"
)

const (
	thisMachine      = "local"
	sshVariable      = "ULTRAVM_SSH" // another program than ssh. Gets the machine and the command
	sshFailed        = 255           // its exit status if there is no connection
	idFile           = "id"
	startTimeLimit   = 10 * time.Second
	abandonedAfter   = 10 * time.Minute // a worker ends if nobody needs its results any more
	giveUpAfter      = 10 * time.Minute
	sysSyncFS        = 306 // syncfs(), which Go has no name for
	clockBootTime    = 7   // CLOCK_BOOTTIME, which goes on while the computer sleeps
	maxSocketAddress = 107
)

var swarmID = regexp.MustCompile(`^[0-9a-f]{16}$`)

// ---- On the worker's machine

func workerDirectory(id string) (string, error) {
	if !swarmID.MatchString(id) {
		return "", errors.New("this command is only for ultravm itself")
	}
	cache, err := os.UserCacheDir()
	return filepath.Join(cache, "ultravm", id), err
}

func timeSinceBoot() time.Duration {
	var now syscall.Timespec
	syscall.Syscall(syscall.SYS_CLOCK_GETTIME, clockBootTime, uintptr(unsafe.Pointer(&now)), 0)
	return time.Duration(now.Nano())
}

func connectCommand(arguments []string) (int, error) {
	if len(arguments) != 1 {
		return ultravmFailed, errors.New("connect needs the ID of a swarm")
	}
	directory, err := workerDirectory(arguments[0])
	if err != nil {
		return ultravmFailed, err
	}
	if err := os.MkdirAll(directory, 0o700); err != nil {
		return ultravmFailed, err
	}
	connection, err := findOrStartWorker(directory, arguments[0])
	if err != nil {
		return ultravmFailed, err
	}
	done := make(chan struct{}, 2)
	go func() { io.Copy(connection, os.Stdin); done <- struct{}{} }()
	go func() { io.Copy(os.Stdout, connection); done <- struct{}{} }()
	<-done // either side has gone, so the connection is of no more use
	return 0, nil
}

func findOrStartWorker(directory, id string) (net.Conn, error) {
	socket := filepath.Join(directory, "socket")
	if connection, err := net.Dial("unix", socket); err == nil {
		return connection, nil
	}
	if err := startWorker(directory, id); err != nil {
		return nil, err
	}
	for deadline := time.Now().Add(startTimeLimit); ; time.Sleep(10 * time.Millisecond) {
		connection, err := net.Dial("unix", socket)
		if err == nil {
			return connection, nil
		}
		if time.Now().After(deadline) {
			return nil, fmt.Errorf("the worker does not start, see %s/log: %w", directory, err)
		}
	}
}

// startWorker does no harm if there is one, because only one can have the lock.
func startWorker(directory, id string) error {
	program, err := os.Executable()
	if err != nil {
		return err
	}
	log, err := os.OpenFile(filepath.Join(directory, "log"),
		os.O_CREATE|os.O_APPEND|os.O_WRONLY, 0o600)
	if err != nil {
		return err
	}
	defer log.Close()
	command := exec.Command(program, "worker", id)
	command.Stdout, command.Stderr = log, log
	command.SysProcAttr = &syscall.SysProcAttr{Setsid: true}
	if err := command.Start(); err != nil {
		return err
	}
	return command.Process.Release()
}

func workerCommand(arguments []string) (int, error) {
	if len(arguments) != 1 {
		return ultravmFailed, errors.New("worker needs the ID of a swarm")
	}
	directory, err := workerDirectory(arguments[0])
	if err != nil {
		return ultravmFailed, err
	}
	lock, err := (&swarm{directory: directory}).tryLock()
	if err != nil || lock == nil {
		return 0, err // there is one already
	}
	fvm, err := findFVM()
	if err != nil {
		return ultravmFailed, err
	}
	// Whatever is there belongs to a worker that has crashed, and its results are lost
	files := filepath.Join(directory, "files")
	if err := errors.Join(os.RemoveAll(files), os.Mkdir(files, 0o700)); err != nil {
		return ultravmFailed, err
	}
	listener, err := listenOn(filepath.Join(directory, "socket"))
	if err != nil {
		return ultravmFailed, err
	}
	executor := &vmExecutor{fvm: fvm, directory: files}
	w := newWorker(context.Background(), files, executor, timeSinceBoot)
	leash, err := startLeash(filepath.Join(directory, "lease"), w.finish)
	if err != nil {
		return ultravmFailed, err
	}
	w.tightenLeash = leash.set
	server := newWorkerServer(w)
	go server.Serve(listener)
	for w.ctx.Err() == nil && !w.isAbandoned(abandonedAfter) {
		select {
		case <-w.ctx.Done():
		case <-time.After(time.Second):
		}
	}
	w.finish()
	w.waitUntilIdle()
	limited, cancel := context.WithTimeout(context.Background(), time.Second) // for our last reply
	defer cancel()
	server.Shutdown(limited)
	return 0, os.RemoveAll(directory)
}

func listenOn(socket string) (net.Listener, error) {
	if len(socket) > maxSocketAddress {
		return nil, fmt.Errorf("the path %s is too long for a socket. Set XDG_CACHE_HOME", socket)
	}
	os.Remove(socket) // of a worker that has crashed: we have the lock
	return net.Listen("unix", socket)
}

// vmExecutor runs jobs with fvm.
type vmExecutor struct {
	fvm       string
	directory string
	image     *heldImage // until this process ends
}

func (e *vmExecutor) local(plan *swarm) *swarm {
	here := *plan
	here.WorkingDir = e.directory
	if plan.Input != "" {
		here.Input = filepath.Join(e.directory, "input")
	}
	return &here
}

func (e *vmExecutor) prepare(_ context.Context, plan *swarm, input string) error {
	here := e.local(plan)
	if input != "" {
		if err := os.Mkdir(here.Input, 0o700); err != nil {
			return err
		}
		if err := unpackArchive(input, here.Input); err != nil {
			return err
		}
	}
	var err error
	if e.image, err = holdImage(e.fvm, here.WorkingDir, here.imageToRun()); err != nil {
		return fmt.Errorf("%w. It needs the same version of %s as the others, which ultravm "+
			"setup copies", err, plan.Image)
	}
	return tryImage(e.fvm, here)
}

func (e *vmExecutor) check(_ context.Context, plan *swarm) error {
	return tryImage(e.fvm, e.local(plan))
}

func (e *vmExecutor) execute(ctx context.Context, plan *swarm, a attempt,
	archive string) (event, error) {
	directory := archive + ".d"
	defer os.RemoveAll(directory)
	result, err := e.local(plan).execute(ctx, e.fvm, a.Job, directory)
	if err == nil && ctx.Err() == nil {
		err = packArchive(directory, archive)
	}
	return result, err
}

// ---- On ours

// pipeConnection is a program whose input and output are a connection.
type pipeConnection struct {
	io.ReadCloser
	io.WriteCloser
	command *exec.Cmd
	closing sync.Once
}

type pipeAddress struct{}

func (pipeAddress) Network() string { return "pipe" }
func (pipeAddress) String() string  { return "pipe" }

// Close may be called several times at once.
func (p *pipeConnection) Close() error {
	p.closing.Do(func() {
		p.WriteCloser.Close()
		p.command.Process.Kill()
		p.command.Wait()
	})
	return nil
}

func (p *pipeConnection) LocalAddr() net.Addr  { return pipeAddress{} }
func (p *pipeConnection) RemoteAddr() net.Addr { return pipeAddress{} }

// The pipes of a program are files that Go can wait for with a deadline.
func (p *pipeConnection) SetReadDeadline(t time.Time) error {
	return p.ReadCloser.(*os.File).SetReadDeadline(t)
}

func (p *pipeConnection) SetWriteDeadline(t time.Time) error {
	if file, ok := p.WriteCloser.(interface{ SetWriteDeadline(time.Time) error }); ok {
		return file.SetWriteDeadline(t)
	}
	return nil
}

func (p *pipeConnection) SetDeadline(t time.Time) error {
	return errors.Join(p.SetReadDeadline(t), p.SetWriteDeadline(t))
}

func connectCommandFor(machine, id string) (*exec.Cmd, error) {
	if machine == thisMachine {
		program, err := os.Executable()
		return exec.Command(program, "connect", id), err
	}
	// ssh does not read the settings of a login, and ~/.local/bin is often only added there
	remote := `PATH="$HOME/.local/bin:$PATH" exec ultravm connect ` + id
	return commandOn(context.Background(), machine, remote), nil
}

func commandOn(ctx context.Context, machine, remote string) *exec.Cmd {
	if program := os.Getenv(sshVariable); program != "" {
		return exec.CommandContext(ctx, program, machine, remote)
	}
	return exec.CommandContext(ctx, "ssh", "-T", "-o", "BatchMode=yes", "-o", "ConnectTimeout=10",
		"-o", "ServerAliveInterval=10", "-o", "ServerAliveCountMax=2", "--", machine, remote)
}

// lastWords keeps the end of what a program says.
type lastWords struct {
	mutex sync.Mutex
	text  []byte
}

func (l *lastWords) Write(data []byte) (int, error) {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	l.text = append(l.text, data...)
	l.text = l.text[max(0, len(l.text)-tailLength):]
	return len(data), nil
}

func (l *lastWords) String() string {
	l.mutex.Lock()
	defer l.mutex.Unlock()
	lines := strings.Split(strings.TrimSpace(string(l.text)), "\n")
	return printable(lines[len(lines)-1], 200)
}

// dialMachine keeps what the program says in `complaints`, to explain why there is no connection.
func dialMachine(machine, id string, complaints *lastWords) (net.Conn, error) {
	command, err := connectCommandFor(machine, id)
	if err != nil {
		return nil, err
	}
	command.Stderr = complaints
	command.WaitDelay = time.Second
	input, err := command.StdinPipe()
	if err != nil {
		return nil, err
	}
	output, err := command.StdoutPipe()
	if err != nil {
		return nil, err
	}
	if err := startBound(command); err != nil {
		return nil, err
	}
	return &pipeConnection{ReadCloser: output, WriteCloser: input, command: command}, nil
}

func checkNames(machines []string) error {
	seen := map[string]bool{}
	for _, name := range machines {
		if name == "" || strings.HasPrefix(name, "-") || seen[name] {
			return fmt.Errorf("the machines need different names, not %q", machines)
		}
		seen[name] = true
	}
	return nil
}

func (s *swarm) checkMachines() error {
	if err := checkNames(s.Machines); err != nil {
		return err
	}
	if len(s.Machines) > 0 && (s.Lease < 1 || s.Tries < 1) {
		return errors.New("--lease and --tries have to be at least 1")
	}
	return nil
}

// id is the same for all runs of this swarm, so that a resume finds the workers.
func (s *swarm) id() (string, error) {
	path := filepath.Join(s.directory, idFile)
	text, err := os.ReadFile(path)
	if err == nil && swarmID.Match(text) {
		return string(text), nil
	}
	name := make([]byte, 8)
	rand.Read(name)
	id := hex.EncodeToString(name)
	return id, os.WriteFile(path, []byte(id), 0o600)
}

// nextEpoch returns a higher number every time, even after a power failure.
func (s *swarm) nextEpoch() (int64, error) {
	path := filepath.Join(s.directory, "epoch")
	text, err := os.ReadFile(path)
	if err != nil && !errors.Is(err, os.ErrNotExist) {
		return 0, err
	}
	epoch, _ := strconv.ParseInt(string(text), 10, 64)
	epoch++
	file, err := os.Create(path + ".new")
	if err != nil {
		return 0, err
	}
	_, err = file.WriteString(strconv.FormatInt(epoch, 10))
	if err = errors.Join(err, file.Sync(), file.Close()); err != nil {
		return 0, err
	}
	if err := os.Rename(path+".new", path); err != nil {
		return 0, err
	}
	return epoch, s.persist()
}

// persist waits until all that we have written is safe from a power failure.
func (s *swarm) persist() error {
	directory, err := os.Open(s.directory)
	if err != nil {
		return err
	}
	defer directory.Close()
	_, _, number := syscall.Syscall(sysSyncFS, directory.Fd(), 0, 0)
	if number != 0 {
		return fmt.Errorf("cannot write the results to the disk: %w", number)
	}
	return nil
}

func (s *swarm) runOnMachines(ctx context.Context, record *recorder,
	isWanted func(jobState) bool) error {
	leftovers, _ := filepath.Glob(filepath.Join(s.directory, incomingPrefix+"*"))
	for _, directory := range leftovers {
		os.RemoveAll(directory)
	}
	events, err := s.readRecord()
	if err != nil {
		return err
	}
	c := &cluster{swarm: s, record: record, tries: s.Tries, giveUp: giveUpAfter,
		lease: time.Duration(s.Lease * float64(time.Second)), persist: s.persist,
		unpack: unpackArchive, note: s.note}
	if c.input, err = s.packInput(); err != nil {
		return err
	}
	if c.epoch, err = s.nextEpoch(); err != nil {
		return err
	}
	id, err := s.id()
	if err != nil {
		return err
	}
	for _, name := range s.Machines {
		m := newMachine(name, nil)
		m.connect = func() workerAPI {
			return newHTTPWorker(func(context.Context) (net.Conn, error) {
				return dialMachine(name, id, &m.complaints)
			})
		}
		c.machines = append(c.machines, m)
	}
	c.takeOver(events, isWanted)
	return c.run(ctx)
}
