// SPDX-License-Identifier: GPL-2.0-only
// Tests of what happens when the network, the browser or the server fails.

package main

import (
	"context"
	"encoding/json"
	"io"
	"math/rand/v2"
	"net"
	"os/exec"
	"strconv"
	"strings"
	"sync"
	"testing"
	"time"

	"github.com/coder/websocket"
)

func withFastHeartbeat(o *options) { o.heartbeat = 200 * time.Millisecond }

// badNetwork is a proxy in front of a site. It can go silent, which looks like a slow network to
// both sides: connections stay open, but nothing arrives. And it can cut all connections.
type badNetwork struct {
	url         string
	mutex       sync.Mutex
	isSilent    bool
	speaking    chan struct{} // closed when it is not silent any more
	connections []net.Conn
}

func startBadNetwork(t *testing.T, s site) *badNetwork {
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	n := &badNetwork{url: "http://" + listener.Addr().String(), speaking: make(chan struct{})}
	t.Cleanup(func() { listener.Close(); n.setSilent(false); n.cut() })
	go func() {
		for {
			browser, err := listener.Accept()
			if err != nil {
				return
			}
			server, err := net.Dial("tcp", strings.TrimPrefix(s.URL, "http://"))
			if err != nil {
				browser.Close()
				continue
			}
			n.mutex.Lock()
			n.connections = append(n.connections, browser, server)
			n.mutex.Unlock()
			go n.copy(browser, server)
			go n.copy(server, browser)
		}
	}()
	return n
}

func (n *badNetwork) copy(to, from net.Conn) {
	defer to.Close()
	defer from.Close()
	buffer := make([]byte, 4096)
	for {
		count, err := from.Read(buffer)
		n.mutex.Lock()
		isSilent, speaking := n.isSilent, n.speaking
		n.mutex.Unlock()
		if isSilent {
			<-speaking // also holds back that the other side has closed the connection
		}
		if err != nil {
			return
		}
		time.Sleep(time.Millisecond) // about 4 MB/s, so that there is time to fail
		if _, err := to.Write(buffer[:count]); err != nil {
			return
		}
	}
}

func (n *badNetwork) setSilent(isSilent bool) {
	n.mutex.Lock()
	defer n.mutex.Unlock()
	if n.isSilent && !isSilent {
		close(n.speaking)
		n.speaking = make(chan struct{})
	}
	n.isSilent = isSilent
}

func (n *badNetwork) cut() {
	n.mutex.Lock()
	defer n.mutex.Unlock()
	for _, connection := range n.connections {
		connection.(*net.TCPConn).SetLinger(0) // what is under way gets lost
		connection.Close()
	}
	n.connections = nil
}

func (s site) only(t *testing.T) *session {
	t.Helper()
	var found *session
	s.sessions.Range(func(_, value any) bool { found = value.(*session); return false })
	if found == nil {
		t.Fatal("there is no session")
	}
	return found
}

func eventually(t *testing.T, what string, condition func() bool) {
	t.Helper()
	deadline := time.Now().Add(5 * time.Second)
	for ; !condition(); time.Sleep(10 * time.Millisecond) {
		if time.Now().After(deadline) {
			t.Fatalf("this did not happen: %s", what)
		}
	}
}

func (s *session) currentConnection() *connection {
	s.mutex.Lock()
	defer s.mutex.Unlock()
	return s.connection
}

func (s *session) isConnected() bool { return s.currentConnection() != nil }

const minLosses = 5 // otherwise the test proves little

// The page's own code has to get everything across, exactly once and in order.
func TestBadNetwork(t *testing.T) {
	t.Parallel()
	node, err := exec.LookPath("node")
	if err != nil {
		t.Fatal("this test needs Node.js 22 or newer, to run the code of the page")
	}
	for round := range 3 {
		t.Run(strconv.Itoa(round), func(t *testing.T) {
			t.Parallel()
			s := startSite(t, fakeInstallation(t), withFastHeartbeat)
			n := startBadNetwork(t, s)
			ctx, cancel := context.WithTimeout(context.Background(), 60*time.Second)
			defer cancel()
			go func() {
				for ctx.Err() == nil {
					time.Sleep(time.Duration(20+rand.IntN(250)) * time.Millisecond)
					if rand.IntN(3) == 0 {
						n.setSilent(true)
						time.Sleep(time.Duration(rand.IntN(900)) * time.Millisecond)
						n.setSilent(false)
					} else {
						n.cut()
					}
				}
			}()
			url := strings.Replace(n.url, "http", "ws", 1) + "/terminal"
			visitor := exec.CommandContext(ctx, node, "testdata/visitor.mjs", url)
			output, err := visitor.CombinedOutput()
			cancel()
			var result struct {
				Problem string
				Losses  int
			}
			if err != nil || json.Unmarshal(output, &result) != nil {
				t.Fatalf("%v: %s", err, output)
			}
			if result.Problem != "" || result.Losses < minLosses {
				t.Errorf("after %d losses: %s", result.Losses, result.Problem)
			}
			t.Logf("%d losses", result.Losses)
		})
	}
}

func TestSilentNetworkIsNoticedAndSurvived(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), withFastHeartbeat)
	n := startBadNetwork(t, s)
	b := visit(t, site{Server: s.Server, handler: s.handler}, nil)
	b.waitFor("$")
	b.socket.CloseNow()
	b.reconnect(n.url)
	b.press("x=kept\n")
	b.waitFor("x=kept")
	session := s.only(t)
	n.setSilent(true)
	eventually(t, "the server gives up", func() bool { return !session.isConnected() })
	n.setSilent(false)
	b.reconnect(n.url)
	b.press("echo $x and ali''ve\n")
	b.waitFor("kept and alive")
}

func TestLostVisitorDoesNotKeepTheVM(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), func(o *options) {
		withFastHeartbeat(o)
		o.limits.grace = time.Second
		o.limits.total = 1
	})
	n := startBadNetwork(t, s)
	b := &browser{t: t, socket: connect(t, n.url, nil)}
	b.send(websocket.MessageText, `{"type":"hello"}`)
	b.waitFor("$")
	session := s.only(t)
	n.setSilent(true)
	eventually(t, "the VM ends", func() bool {
		session.mutex.Lock()
		defer session.mutex.Unlock()
		return session.ended != nil && *session.ended == endedByLoss
	})
	visit(t, s, nil).waitFor("$") // there is room again

	n.setSilent(false)
	b.reconnect(s.URL)
	b.waitForEnd(endedByLoss)
	eventually(t, "the session is forgotten", func() bool {
		_, isKnown := s.sessions.Load(session.token)
		return !isKnown
	})
	b.ended = ""
	b.reconnect(s.URL)
	b.waitForEnd(unknownSession)
}

func TestFrozenBrowserIsDisconnected(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), withFastHeartbeat)
	b := visit(t, s, nil)
	b.waitFor("$")
	session := s.only(t)
	// This library only answers pings while it reads
	eventually(t, "the server gives up", func() bool { return !session.isConnected() })
}

func TestProgramThatDoesNotReadIsNoReasonToDisconnect(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), withFastHeartbeat)
	b := visit(t, s, nil)
	b.press("stty raw -echo; echo rea''dy; sleep 2; echo aw''ake; head -c 200000 | wc -c\n")
	b.waitFor("ready")
	connection := s.only(t).currentConnection()
	for range 20 {
		b.press(strings.Repeat("0123456789", 1000))
	}
	b.waitFor("awake")
	b.waitFor("200000")
	if s.only(t).currentConnection() != connection {
		t.Error("the connection was replaced")
	}
}

func TestNewConnectionReplacesTheOld(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), withFastHeartbeat)
	b := visit(t, s, nil)
	b.waitFor("$")
	old := b.socket
	b.reconnect(s.URL)
	b.press("echo he''re\n")
	b.waitFor("here")
	ctx, cancel := context.WithTimeout(context.Background(), 2*time.Second)
	defer cancel()
	for {
		if _, _, err := old.Read(ctx); err != nil {
			break
		}
	}
	if ctx.Err() != nil {
		t.Error("the old connection still works")
	}
}

func TestWrongHello(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), withFastHeartbeat)
	b := visit(t, s, nil)
	b.waitFor("$")
	for _, hello := range []string{
		`{"type":"hello","session":"` + b.started.Session + `","bytes":999999}`,
		`{"type":"hello","session":"` + b.started.Session + `","bytes":-1}`,
		`{"type":"hello","session":"guessed"}`,
		`{"type":"resize"}`,
		`nonsense`,
	} {
		socket := connect(t, s.URL, nil)
		err := socket.Write(context.Background(), websocket.MessageText, []byte(hello))
		if err != nil {
			t.Fatal(err)
		}
		ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
		_, data, err := socket.Read(ctx)
		cancel()
		if err == nil && !strings.Contains(string(data), `"ended"`) {
			t.Errorf("%s was answered with %s", hello, data)
		}
	}
	b.press("echo still he''re\n")
	b.waitFor("still here")
}

func TestTelemetryReaderOnSilentNetwork(t *testing.T) {
	t.Parallel()
	ours, theirs := net.Pipe() // without any buffer: writes block until somebody reads
	defer theirs.Close()
	telemetry := newTelemetry(1, 1)
	done := make(chan struct{})
	go func() { telemetry.serveReader(ours); close(done) }()
	eventually(t, "it is connected", telemetry.hasReaders)
	for range readerBacklog + 10 {
		telemetry.publish(event{Event: "server"})
	}
	if telemetry.hasReaders() {
		t.Error("a reader that takes nothing is still connected")
	}
	go io.Copy(io.Discard, theirs)
	<-done
}
