// SPDX-License-Identifier: GPL-2.0-only
// Runs several commands at the same time in one VM. The other side is src/agent/multiplexer.c, and
// multiplexer.h describes what they say to each other.
//
// The VM is not to be trusted: everything from it is checked, and nothing takes more memory than
// its window.

package main

import (
	"encoding/binary"
	"errors"
	"io"
	"sync"
)

const (
	muxHeaderSize = 6
	muxMaxPayload = 32 << 10
	muxStreams    = 8
	muxWindow     = 64 << 10

	muxArgument = 'A'
	muxStart    = 'X'
	muxInput    = 'I'
	muxInputEnd = 'i'
	muxSize     = 'T'
	muxKill     = 'K'
	muxOutput   = 'O'
	muxErrors   = 'E'
	muxExit     = 'Q'
	muxPassedOn = 'W'

	maxErrorText = 4 << 10 // of a command; the rest is dropped
)

var (
	errGuestGone     = errors.New("the VM has ended")
	errGuestProtocol = errors.New("the VM sent something wrong")
	errGuestBusy     = errors.New("too many things are going on in this VM, try again")
)

type guest struct {
	mutex   sync.Mutex
	streams [muxStreams]*guestCommand
	gone    bool

	// Frames to send, in order. Sending never waits: the VM may be waiting for us at that moment.
	// The windows keep this short.
	sending sync.Mutex
	more    *sync.Cond
	queue   [][]byte
	closed  bool
}

// guestCommand is a command that runs in the VM. Read gives its output, Write is its input.
type guestCommand struct {
	guest  *guest
	number byte

	mutex     sync.Mutex
	changed   *sync.Cond
	output    []byte
	errorText []byte
	maySend   int
	discard   bool // nobody wants the output any more
	ended     bool
	status    int   // once it has ended
	failure   error // why there will be no status
}

// newGuest takes over a multiplexer that has just started, with its terminal.
func newGuest(in io.WriteCloser, size terminalSize) (*guest, *guestCommand) {
	g := &guest{}
	g.more = sync.NewCond(&g.sending)
	terminal := g.newCommand(0)
	g.streams[0] = terminal
	terminal.resize(size)
	go g.sendQueue(in)
	return g, terminal
}

func (g *guest) newCommand(number byte) *guestCommand {
	c := &guestCommand{guest: g, number: number, maySend: muxWindow}
	c.changed = sync.NewCond(&c.mutex)
	return c
}

func (g *guest) send(kind, number byte, payload []byte) {
	frame := make([]byte, muxHeaderSize, muxHeaderSize+len(payload))
	frame[0], frame[1] = kind, number
	binary.LittleEndian.PutUint32(frame[2:], uint32(len(payload)))
	g.sending.Lock()
	defer g.sending.Unlock()
	if !g.closed {
		g.queue = append(g.queue, append(frame, payload...))
		g.more.Signal()
	}
}

func (g *guest) sendQueue(in io.WriteCloser) {
	defer in.Close()
	for {
		g.sending.Lock()
		for len(g.queue) == 0 && !g.closed {
			g.more.Wait()
		}
		frames := g.queue
		g.queue = nil
		isClosed := g.closed
		g.sending.Unlock()
		if isClosed {
			return
		}
		for _, frame := range frames {
			if _, err := in.Write(frame); err != nil {
				return // receive() notices as well
			}
		}
	}
}

func (g *guest) start(arguments ...string) (*guestCommand, error) {
	g.mutex.Lock()
	defer g.mutex.Unlock()
	if g.gone {
		return nil, errGuestGone
	}
	for number := byte(1); number < muxStreams; number++ {
		if g.streams[number] != nil {
			continue
		}
		c := g.newCommand(number)
		for _, argument := range arguments {
			g.send(muxArgument, number, []byte(argument))
		}
		g.send(muxStart, number, nil)
		g.streams[number] = c
		return c, nil
	}
	return nil, errGuestBusy
}

// running counts the commands that have not ended, including the terminal.
func (g *guest) running() int {
	g.mutex.Lock()
	defer g.mutex.Unlock()
	count := 0
	for _, c := range g.streams {
		if c != nil {
			count++
		}
	}
	return count
}

// receive handles everything from the VM until its end.
func (g *guest) receive(from io.Reader) {
	err := g.receiveFrames(from)
	g.sending.Lock()
	g.closed, g.queue = true, nil
	g.more.Signal()
	g.sending.Unlock()
	g.mutex.Lock()
	defer g.mutex.Unlock()
	g.gone = true
	for _, c := range g.streams {
		if c != nil {
			c.fail(err)
		}
	}
}

func (g *guest) receiveFrames(from io.Reader) error {
	header := make([]byte, muxHeaderSize)
	payload := make([]byte, muxMaxPayload)
	for {
		if _, err := io.ReadFull(from, header); err != nil {
			return errGuestGone
		}
		length := binary.LittleEndian.Uint32(header[2:])
		if length > muxMaxPayload || header[1] >= muxStreams {
			return errGuestProtocol
		}
		if _, err := io.ReadFull(from, payload[:length]); err != nil {
			return errGuestGone
		}
		g.mutex.Lock()
		c := g.streams[header[1]]
		g.mutex.Unlock()
		if c == nil {
			return errGuestProtocol
		}
		if err := c.handle(header[0], payload[:length]); err != nil {
			return err
		}
		if header[0] == muxExit { // from now on, nothing for the old command is sent any more
			g.mutex.Lock()
			g.streams[header[1]] = nil
			g.mutex.Unlock()
		}
	}
}

func (c *guestCommand) handle(kind byte, payload []byte) error {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	defer c.changed.Broadcast()
	switch kind {
	case muxOutput:
		if c.discard {
			c.passedOn(len(payload))
			return nil
		}
		if len(c.output)+len(payload) > muxWindow {
			return errGuestProtocol
		}
		c.output = append(c.output, payload...)
		return nil
	case muxErrors:
		room := min(maxErrorText-len(c.errorText), len(payload))
		c.errorText = append(c.errorText, payload[:room]...)
		c.passedOn(len(payload))
		return nil
	}
	if len(payload) != 4 {
		return errGuestProtocol
	}
	number := binary.LittleEndian.Uint32(payload)
	switch kind {
	case muxPassedOn:
		if number > muxWindow || c.maySend+int(number) > muxWindow {
			return errGuestProtocol
		}
		c.maySend += int(number)
	case muxExit:
		c.ended, c.status = true, int(number&0xff)
	default:
		return errGuestProtocol
	}
	return nil
}

// passedOn lets the VM send more.
func (c *guestCommand) passedOn(count int) {
	if count > 0 && !c.ended {
		number := binary.LittleEndian.AppendUint32(nil, uint32(count))
		c.guest.send(muxPassedOn, c.number, number)
	}
}

func (c *guestCommand) fail(err error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	if !c.ended {
		c.ended, c.failure = true, err
	}
	c.changed.Broadcast()
}

func (c *guestCommand) Read(buffer []byte) (int, error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	for len(c.output) == 0 && !c.ended {
		c.changed.Wait()
	}
	if len(c.output) == 0 {
		if c.failure != nil {
			return 0, c.failure
		}
		return 0, io.EOF
	}
	count := copy(buffer, c.output)
	c.output = c.output[count:]
	c.passedOn(count)
	return count, nil
}

// Write returns when all of it is on its way to the VM, which has room for it.
func (c *guestCommand) Write(data []byte) (int, error) {
	written := 0
	for written < len(data) {
		c.mutex.Lock()
		for c.maySend == 0 && !c.ended {
			c.changed.Wait()
		}
		count := min(len(data)-written, c.maySend, muxMaxPayload)
		hasEnded := c.ended
		c.maySend -= count
		c.mutex.Unlock()
		if hasEnded {
			return written, io.ErrClosedPipe
		}
		c.guest.send(muxInput, c.number, data[written:written+count])
		written += count
	}
	return written, nil
}

func (c *guestCommand) closeInput() {
	c.guest.send(muxInputEnd, c.number, nil)
}

func (c *guestCommand) resize(size terminalSize) {
	payload := binary.LittleEndian.AppendUint16(nil, size.Rows)
	c.guest.send(muxSize, c.number, binary.LittleEndian.AppendUint16(payload, size.Columns))
}

// abandon ends the command if it still runs, whose output nobody reads any more.
func (c *guestCommand) abandon() {
	c.mutex.Lock()
	hasEnded, unread := c.ended, len(c.output)
	c.discard, c.output = true, nil
	c.passedOn(unread)
	c.mutex.Unlock()
	if !hasEnded {
		c.guest.send(muxKill, c.number, nil)
	}
}

// wait returns the exit status and the messages of the command.
func (c *guestCommand) wait() (int, string, error) {
	c.mutex.Lock()
	defer c.mutex.Unlock()
	for !c.ended {
		c.changed.Wait()
	}
	return c.status, string(c.errorText), c.failure
}
