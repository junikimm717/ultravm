// SPDX-License-Identifier: GPL-2.0-only
// Tests of the whole backend, as a browser sees it. They run against testdata/fvm, a shell script
// that behaves like fvm but starts no VM. With "-args -real" they also run against the real fvm.

package main

import (
	"bufio"
	"bytes"
	"context"
	"encoding/json"
	"flag"
	"net"
	"net/http"
	"net/http/httptest"
	"os"
	"path/filepath"
	"strings"
	"testing"
	"time"

	"github.com/coder/websocket"
)

var withRealVMs = flag.Bool("real", false, "also test with real VMs, which needs /dev/kvm")

type site struct {
	*httptest.Server
	*handler
	stop context.CancelFunc
}

func startSite(t *testing.T, i installation, change func(*options)) site {
	o := options{image: "playground", network: "none", diskMiB: 64}
	o.limits = limits{
		total: 5, perClient: 3, duration: time.Minute, idle: time.Minute, grace: time.Minute,
	}
	o.heartbeat = 10 * time.Second
	if change != nil {
		change(&o)
	}
	ctx, cancel := context.WithCancel(context.Background())
	telemetry := newTelemetry(o.limits.total, 1088)
	go telemetry.sampleWhileWanted(ctx)
	handler := newHandler(ctx, i, o, telemetry)
	server := httptest.NewServer(handler)
	t.Cleanup(func() { cancel(); server.Close() })
	return site{server, handler, cancel}
}

func fakeInstallation(t *testing.T) installation {
	directory, err := filepath.Abs("testdata")
	if err != nil {
		t.Fatal(err)
	}
	return installation{directory}
}

// browser is one visitor.
type browser struct {
	t        *testing.T
	socket   *websocket.Conn
	started  toBrowser
	samples  []event
	slowness time.Duration // before answering how fast it is
	screen   bytes.Buffer
	ended    string // the message, once the VM has ended
	lazy     bool   // does not tell the server that it has shown the output
}

func connect(t *testing.T, url string, header http.Header) *websocket.Conn {
	t.Helper()
	dial := &websocket.DialOptions{HTTPHeader: header}
	socket, _, err := websocket.Dial(context.Background(), url+"/terminal", dial)
	if err != nil {
		t.Fatal(err)
	}
	socket.SetReadLimit(1 << 20)
	t.Cleanup(func() { socket.CloseNow() })
	return socket
}

func visit(t *testing.T, s site, header http.Header) *browser {
	t.Helper()
	b := &browser{t: t, socket: connect(t, s.URL, header)}
	b.send(websocket.MessageText, `{"type":"hello","rows":33,"columns":99}`)
	return b
}

// reconnect continues the session, having received everything that is on the screen.
func (b *browser) reconnect(url string) {
	b.t.Helper()
	b.socket = connect(b.t, url, nil)
	hello := map[string]any{"type": "hello", "session": b.started.Session, "bytes": b.screen.Len()}
	text, _ := json.Marshal(hello)
	b.send(websocket.MessageText, string(text))
}

func (b *browser) send(kind websocket.MessageType, text string) {
	b.t.Helper()
	if err := b.socket.Write(context.Background(), kind, []byte(text)); err != nil {
		b.t.Fatal(err)
	}
}

func (b *browser) press(keys string) { b.t.Helper(); b.send(websocket.MessageBinary, keys) }

// waitUntil handles messages until the condition holds.
func (b *browser) waitUntil(what string, condition func() bool) {
	b.t.Helper()
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	for !condition() {
		kind, data, err := b.socket.Read(ctx)
		if err != nil {
			b.t.Fatalf("waiting for %s: %v; on the screen: %.300q", what, err, b.screen.String())
		}
		if kind == websocket.MessageBinary {
			b.screen.Write(data)
			if !b.lazy {
				shown, _ := json.Marshal(map[string]any{"type": "shown", "bytes": b.screen.Len()})
				// Fails if the server has closed the connection. Reading will tell.
				b.socket.Write(context.Background(), websocket.MessageText, shown)
			}
			continue
		}
		var message toBrowser
		if err := json.Unmarshal(data, &message); err != nil {
			b.t.Fatal(err)
		}
		if message.Type == "performance" {
			b.samples = append(b.samples, *message.Sample)
		}
		if message.Type == "started" {
			b.started = message
		}
		if message.Type == "measure" {
			time.Sleep(b.slowness)
			b.socket.Write(context.Background(), websocket.MessageText, []byte(
				`{"type":"timing","pageMs":50,"connectMs":20,"readyMs":120,"keyMs":-7}`))
		}
		if message.Type == "ended" {
			b.ended = message.Message
		}
	}
}

func (b *browser) waitFor(text string) {
	b.t.Helper()
	b.waitUntil(text, func() bool { return strings.Contains(b.screen.String(), text) })
}

func (b *browser) waitForEnd(want ending) {
	b.t.Helper()
	b.waitUntil("the end", func() bool { return b.ended != "" })
	if b.ended != want.message {
		b.t.Errorf("ended with %q, want %q", b.ended, want.message)
	}
}

func testTerminal(t *testing.T, i installation) {
	b := visit(t, startSite(t, i, nil), nil)
	b.press("stty size; echo fir''st\n")
	b.waitFor("33 99")
	b.waitFor("first")
	b.send(websocket.MessageText, `{"type":"resize","rows":44,"columns":111}`)
	b.press("sleep 0.3; stty size\n")
	b.waitFor("44 111")
	b.press("sleep 60 || echo interr''upted\n")
	time.Sleep(300 * time.Millisecond)
	b.press("\x03")
	b.press("exit\n")
	b.waitForEnd(endedByLoggingOut)
}

func TestTerminal(t *testing.T) {
	t.Parallel()
	testTerminal(t, fakeInstallation(t))
}

func TestTerminalInRealVM(t *testing.T) {
	if !*withRealVMs {
		t.Skip("without -args -real")
	}
	// Not the images and limits of the user. tests/run.py has its image in the same place.
	if os.Getenv("FVM_HOME") == "" {
		home, err := filepath.Abs("../build/test-home")
		if err != nil {
			t.Fatal(err)
		}
		t.Setenv("FVM_HOME", home)
	}
	t.Setenv("XDG_CONFIG_HOME", t.TempDir())
	i, err := findInstallation("")
	if err != nil {
		t.Fatal(err)
	}
	if err := i.prepareImage("playground", ""); err != nil {
		t.Fatal(err)
	}
	if _, err := i.tryImage("playground"); err != nil {
		t.Fatal(err)
	}
	testTerminal(t, i)

	s := startSite(t, i, nil)
	b := visit(t, s, nil)
	b.waitFor("Welcome!")
	b.press("dd if=/dev/urandom of=/dev/shm/x bs=1M count=100 2>&1; echo fil''led\n")
	b.waitFor("filled")
	read := telemetryReader(t, s)
	sample := read("vm_sample")
	memory := *sample.MemoryMiB
	if memory < 100 || memory > 600 || *sample.CPUs <= 0 || sample.StartMs <= 0 {
		t.Errorf("implausible after writing 100 MB to memory: %+v", sample)
	}
}

func TestPageOfAnotherSiteIsRefused(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	header := http.Header{"Origin": {"https://elsewhere.example"}}
	dial := &websocket.DialOptions{HTTPHeader: header}
	_, response, err := websocket.Dial(context.Background(), s.URL+"/terminal", dial)
	if err == nil || response.StatusCode != http.StatusForbidden {
		t.Errorf("got %v and %v, want status 403", response, err)
	}
	visit(t, s, http.Header{"Origin": {s.URL}}).waitFor("$")
}

func TestLimits(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), func(o *options) {
		o.limits.total, o.limits.perClient = 3, 2
		o.clientHeader = "X-Visitor"
	})
	from := func(address string) *browser {
		return visit(t, s, http.Header{"X-Visitor": {address}})
	}
	first := from("192.0.2.1")
	first.waitFor("$")
	from("192.0.2.1").waitFor("$")
	refused := from("192.0.2.1")
	refused.waitUntil("the refusal", func() bool { return refused.ended != "" })
	if !strings.Contains(refused.ended, "several") {
		t.Errorf("third VM of one visitor: %q", refused.ended)
	}
	from("192.0.2.2").waitFor("$")
	refused = from("192.0.2.3")
	refused.waitUntil("the refusal", func() bool { return refused.ended != "" })
	if !strings.Contains(refused.ended, "in use") {
		t.Errorf("fourth VM in total: %q", refused.ended)
	}
	first.press("exit\n")
	first.waitForEnd(endedByLoggingOut)
	time.Sleep(100 * time.Millisecond)
	from("192.0.2.3").waitFor("$")
}

func TestEndings(t *testing.T) {
	t.Parallel()
	idle := visit(t, startSite(t, fakeInstallation(t), func(o *options) {
		o.limits.idle = 300 * time.Millisecond
	}), nil)
	idle.waitForEnd(endedByIdling)

	for status, want := range map[string]ending{
		"123": endedByNoPlace, "124": endedByTime, "125": endedByCrash,
	} {
		b := visit(t, startSite(t, fakeInstallation(t), nil), nil)
		b.press("exit " + status + "\n")
		b.waitForEnd(want)
	}

	restarting := startSite(t, fakeInstallation(t), nil)
	b := visit(t, restarting, nil)
	b.waitFor("$")
	restarting.stop()
	b.waitForEnd(endedByRestart)

	abusive := visit(t, startSite(t, fakeInstallation(t), nil), nil)
	abusive.send(websocket.MessageText, `{"type":"shown","bytes":99999999}`)
	abusive.waitForEnd(endedByAbuse)
}

func TestProgramEndsWhenVisitorLeaves(t *testing.T) {
	t.Parallel()
	marker := filepath.Join(t.TempDir(), "alive")
	b := visit(t, startSite(t, fakeInstallation(t), nil), nil)
	b.press("while touch " + marker + "; do sleep 0.05; done\n")
	exists := func() bool { _, err := os.Stat(marker); return err == nil }
	for !exists() {
		time.Sleep(10 * time.Millisecond)
	}
	b.send(websocket.MessageText, `{"type":"leave"}`)
	time.Sleep(500 * time.Millisecond)
	os.Remove(marker)
	time.Sleep(300 * time.Millisecond)
	if exists() {
		t.Error("the program still runs")
	}
}

func quickStart(t *testing.T, s site, origin string) (int, toBrowser) {
	t.Helper()
	body := strings.NewReader(`{"rows":33,"columns":99}`)
	request, err := http.NewRequest(http.MethodPost, s.URL+"/session", body)
	if err != nil {
		t.Fatal(err)
	}
	if origin != "" {
		request.Header.Set("Origin", origin)
	}
	response, err := http.DefaultClient.Do(request)
	if err != nil {
		t.Fatal(err)
	}
	defer response.Body.Close()
	var answer toBrowser
	if response.StatusCode == http.StatusOK {
		if err := json.NewDecoder(response.Body).Decode(&answer); err != nil {
			t.Fatal(err)
		}
	}
	return response.StatusCode, answer
}

func TestQuickStart(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), func(o *options) { o.limits.perClient = 1 })
	if status, _ := quickStart(t, s, "https://elsewhere.example"); status != http.StatusForbidden {
		t.Errorf("a page of another site gets status %d", status)
	}
	_, answer := quickStart(t, s, s.URL)
	if !strings.Contains(string(answer.Output), "$") {
		t.Fatalf("no prompt in the first screen: %q", answer.Output)
	}
	if _, second := quickStart(t, s, s.URL); second.Type != "ended" {
		t.Errorf("the limit does not hold: %+v", second)
	}
	// The WebSocket continues, and does not repeat what is on the screen already
	b := &browser{t: t, started: answer}
	b.screen.Write(answer.Output)
	b.reconnect(s.URL)
	b.press("stty size\n")
	b.waitFor("33 99")
	if prompts := strings.Count(b.screen.String(), "$ stty"); prompts != 1 {
		t.Errorf("%d prompts: %q", prompts, b.screen.String())
	}
}

func TestQuickStartWithoutConnectionEnds(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	quickStart(t, s, s.URL)
	session := s.only(t)
	session.update(func() { session.lostAt = time.Now().Add(-firstConnectionLimit) })
	eventually(t, "the VM ends", func() bool {
		session.mutex.Lock()
		defer session.mutex.Unlock()
		return session.ended != nil && *session.ended == endedByLoss
	})
}

func TestLeavingWithoutTheConnection(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	b := visit(t, s, nil)
	b.waitFor("$")
	b.socket.CloseNow()
	leave := func(token string) int {
		response, err := http.Post(s.URL+"/leave", "text/plain", strings.NewReader(token))
		if err != nil {
			t.Fatal(err)
		}
		response.Body.Close()
		return response.StatusCode
	}
	session := s.only(t)
	leave("guessed")
	if status := leave(strings.Repeat("x", 1000)); status != http.StatusBadRequest {
		t.Errorf("a token that is too long gives status %d", status)
	}
	time.Sleep(200 * time.Millisecond)
	hasEnded := func() bool {
		session.mutex.Lock()
		defer session.mutex.Unlock()
		return session.ended != nil
	}
	if hasEnded() {
		t.Fatal("somebody without the token has ended the session")
	}
	leave(b.started.Session)
	eventually(t, "the VM ends", hasEnded)
}

func TestOutputWaitsForTheBrowser(t *testing.T) {
	t.Parallel()
	b := visit(t, startSite(t, fakeInstallation(t), nil), nil)
	b.lazy = true
	b.press("yes\n")
	b.waitUntil("the limit", func() bool { return b.screen.Len() > maxUnshown })
	ctx, cancel := context.WithTimeout(context.Background(), time.Second)
	defer cancel()
	for {
		_, data, err := b.socket.Read(ctx)
		if err != nil {
			break // nothing more came
		}
		b.screen.Write(data)
		if b.screen.Len() > 2*maxUnshown {
			t.Fatalf("%d bytes came although none were shown", b.screen.Len())
		}
	}
}

// telemetryReader connects, and returns a function that waits for an event with a name.
func telemetryReader(t *testing.T, s site) func(name string) event {
	t.Helper()
	listener, err := net.Listen("tcp", "127.0.0.1:0")
	if err != nil {
		t.Fatal(err)
	}
	ctx, cancel := context.WithCancel(context.Background())
	t.Cleanup(cancel)
	go s.telemetry.serve(ctx, listener)
	connection, err := net.Dial("tcp", listener.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	t.Cleanup(func() { connection.Close() })
	lines := bufio.NewScanner(connection)
	return func(name string) event {
		t.Helper()
		connection.SetReadDeadline(time.Now().Add(10 * time.Second))
		for lines.Scan() {
			var e event
			if err := json.Unmarshal(lines.Bytes(), &e); err != nil {
				t.Fatalf("%v in %s", err, lines.Text())
			}
			if e.Event == name {
				return e
			}
		}
		t.Fatalf("no event %s: %v", name, lines.Err())
		return event{}
	}
}

func TestTelemetry(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	b := visit(t, s, nil)
	b.waitFor("$")
	read := telemetryReader(t, s)
	server := read("server")
	if *server.VMs != 1 || server.MaxVMs != 5 || server.AvailableMiB == 0 {
		t.Errorf("wrong: %+v", server)
	}
	b.press("while :; do :; done\n")
	read("vm_sample")
	read("vm_sample")
	busy := read("vm_sample")
	if busy.CPUPct == nil || *busy.CPUPct < 30 || *busy.CPUPct > 130 {
		t.Errorf("an endless loop shows as %v%% CPU", busy.CPUPct)
	}
	if busy.StartMs <= 0 || *busy.InBytes == 0 || *busy.OutBytes == 0 || *busy.MemoryMiB <= 0 {
		t.Errorf("incomplete: %+v", busy)
	}
	second := visit(t, s, nil)
	if started := read("vm_started"); started.VM != 2 {
		t.Errorf("VM %d has started, want 2", started.VM)
	}
	second.waitFor("$")
	second.press("exit\n")
	if ended := read("vm_ended"); ended.VM != 2 || ended.Reason != "logout" {
		t.Errorf("wrong: %+v", ended)
	}
}

func TestTelemetryWithoutReaderMeasuresNothing(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	read := telemetryReader(t, s)
	b := visit(t, s, nil)
	read("vm_sample")
	s.telemetry.mutex.Lock()
	metrics := s.telemetry.vms[1]
	for reader := range s.telemetry.readers { // the reader leaves
		delete(s.telemetry.readers, reader)
		close(reader)
	}
	s.telemetry.mutex.Unlock()
	time.Sleep(sampleInterval + 200*time.Millisecond) // for a sample that was under way
	before := metrics.lastSample
	b.press("echo still wor''king\n")
	b.waitFor("still working")
	time.Sleep(2*sampleInterval + 200*time.Millisecond)
	if !metrics.lastSample.Equal(before) {
		t.Error("the VM was measured although nobody was connected")
	}
}

func TestVisitorSeesOnlyTheOwnVM(t *testing.T) {
	t.Parallel()
	s := startSite(t, fakeInstallation(t), nil)
	other := visit(t, s, nil)
	other.waitFor("$")
	b := visit(t, s, nil)
	b.waitFor("$")
	b.send(websocket.MessageText, `{"type":"performance","wanted":true}`)
	b.waitUntil("samples", func() bool { return len(b.samples) >= 3 })
	for _, sample := range b.samples {
		if sample.VM != 2 || sample.VMs != nil || sample.Load != nil {
			t.Errorf("not only about the own VM: %+v", sample)
		}
	}
	if len(other.samples) != 0 || !s.telemetry.vms[1].lastSample.IsZero() {
		t.Error("a VM was measured although nobody looks at it")
	}
	b.send(websocket.MessageText, `{"type":"performance","wanted":false}`)
	time.Sleep(sampleInterval + 200*time.Millisecond)
	before := s.telemetry.vms[2].lastSample
	time.Sleep(2 * sampleInterval)
	if !s.telemetry.vms[2].lastSample.Equal(before) {
		t.Error("measuring went on after the visitor had closed the display")
	}
}

func TestSlowTelemetryReaderIsDisconnected(t *testing.T) {
	t.Parallel()
	telemetry := newTelemetry(1, 1)
	slow, _ := telemetry.subscribe()
	for range readerBacklog + 1 {
		telemetry.publish(event{Event: "server"})
	}
	if telemetry.hasReaders() {
		t.Error("it is still connected")
	}
	for range slow { // ends because the channel is closed
	}
}
