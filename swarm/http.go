// SPDX-License-Identifier: GPL-2.0-only
// Carries the messages of protocol.go as HTTP/2 over any connection, such as that of ssh.

package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"net"
	"net/http"
	"net/url"
	"strconv"
	"time"
)

const (
	quietTimeout   = 10 * time.Second // without any data, before we test the connection
	pingTimeout    = 10 * time.Second // for the answer to that
	maxRequestSize = 64 << 20         // the inputs of a swarm can be long
)

func onlyHTTP2() *http.Protocols {
	protocols := new(http.Protocols)
	protocols.SetUnencryptedHTTP2(true) // the connection itself is secure, see remote.go
	return protocols
}

var statuses = map[int]error{
	http.StatusConflict:           errOtherBoot,
	http.StatusPreconditionFailed: errOutdated,
	http.StatusGone:               errGone,
	http.StatusForbidden:          errRefused,
}

// ---- The worker

func reply(writer http.ResponseWriter, value any, err error) {
	if err == nil {
		json.NewEncoder(writer).Encode(value)
		return
	}
	for status, known := range statuses {
		if errors.Is(err, known) {
			http.Error(writer, err.Error(), status)
			return
		}
	}
	http.Error(writer, err.Error(), http.StatusInternalServerError)
}

func decode(writer http.ResponseWriter, request *http.Request, value any) error {
	return json.NewDecoder(http.MaxBytesReader(writer, request.Body, maxRequestSize)).Decode(value)
}

func number(request *http.Request, name string) int64 {
	value, err := strconv.ParseInt(request.URL.Query().Get(name), 10, 64)
	if err != nil {
		return -1
	}
	return value
}

func newWorkerServer(w workerAPI) *http.Server {
	mux := http.NewServeMux()
	mux.HandleFunc("POST /hello", func(writer http.ResponseWriter, request *http.Request) {
		var hello helloRequest
		var answer helloReply
		err := decode(writer, request, &hello)
		if err == nil {
			answer, err = w.hello(request.Context(), hello)
		}
		reply(writer, answer, err)
	})
	mux.HandleFunc("POST /sync", func(writer http.ResponseWriter, request *http.Request) {
		var wishes syncRequest
		var answer syncReply
		err := decode(writer, request, &wishes)
		if err == nil {
			answer, err = w.sync(request.Context(), wishes)
		}
		reply(writer, answer, err)
	})
	mux.HandleFunc("POST /input", func(writer http.ResponseWriter, request *http.Request) {
		data, err := io.ReadAll(http.MaxBytesReader(writer, request.Body, chunkSize))
		if err == nil {
			err = w.putInput(request.Context(), request.URL.Query().Get("boot"),
				number(request, "offset"), data)
		}
		reply(writer, nil, err)
	})
	mux.HandleFunc("GET /result", func(writer http.ResponseWriter, request *http.Request) {
		a := attempt{job(number(request, "job")), int(number(request, "number"))}
		data, err := w.readResult(request.Context(), request.URL.Query().Get("boot"), a,
			number(request, "offset"))
		if err != nil {
			reply(writer, nil, err)
			return
		}
		writer.Header().Set("Content-Length", strconv.Itoa(len(data)))
		writer.Write(data)
	})
	mux.HandleFunc("POST /end", func(writer http.ResponseWriter, request *http.Request) {
		reply(writer, nil, w.end(request.Context(), request.URL.Query().Get("boot"),
			number(request, "epoch")))
	})
	return &http.Server{Handler: mux, Protocols: onlyHTTP2(), HTTP2: &http.HTTP2Config{
		SendPingTimeout: quietTimeout, PingTimeout: pingTimeout}}
}

// ---- The coordinator

type httpWorker struct{ client *http.Client }

// newHTTPWorker uses one connection for everything, and makes a new one if that is dead.
func newHTTPWorker(dial func(ctx context.Context) (net.Conn, error)) *httpWorker {
	return &httpWorker{&http.Client{Transport: &http.Transport{
		Protocols: onlyHTTP2(),
		HTTP2: &http.HTTP2Config{SendPingTimeout: quietTimeout, PingTimeout: pingTimeout,
			WriteByteTimeout: pingTimeout},
		DialContext: func(ctx context.Context, _, _ string) (net.Conn, error) { return dial(ctx) },
	}}}
}

func (h *httpWorker) call(ctx context.Context, method, path string, query url.Values,
	body []byte) ([]byte, error) {
	target := url.URL{Scheme: "http", Host: "worker", Path: path, RawQuery: query.Encode()}
	request, err := http.NewRequestWithContext(ctx, method, target.String(), bytes.NewReader(body))
	if err != nil {
		return nil, err
	}
	response, err := h.client.Do(request)
	if err != nil {
		return nil, err
	}
	defer response.Body.Close()
	data, err := io.ReadAll(io.LimitReader(response.Body, maxRequestSize))
	if err != nil {
		return nil, err
	}
	if response.StatusCode == http.StatusOK {
		return data, nil
	}
	message := string(bytes.TrimSpace(data))
	if known := statuses[response.StatusCode]; known != nil {
		return nil, fmt.Errorf("%w: %s", known, message)
	}
	return nil, errors.New(message)
}

func (h *httpWorker) exchange(ctx context.Context, path string, request, answer any) error {
	body, err := json.Marshal(request)
	if err != nil {
		return err
	}
	data, err := h.call(ctx, http.MethodPost, path, nil, body)
	if err != nil {
		return err
	}
	return json.Unmarshal(data, answer)
}

func (h *httpWorker) hello(ctx context.Context, r helloRequest) (answer helloReply, err error) {
	err = h.exchange(ctx, "/hello", r, &answer)
	return answer, err
}

func (h *httpWorker) sync(ctx context.Context, r syncRequest) (answer syncReply, err error) {
	err = h.exchange(ctx, "/sync", r, &answer)
	return answer, err
}

func (h *httpWorker) putInput(ctx context.Context, boot string, offset int64, data []byte) error {
	query := url.Values{"boot": {boot}, "offset": {strconv.FormatInt(offset, 10)}}
	_, err := h.call(ctx, http.MethodPost, "/input", query, data)
	return err
}

func (h *httpWorker) readResult(ctx context.Context, boot string, a attempt,
	offset int64) ([]byte, error) {
	query := url.Values{"boot": {boot}, "offset": {strconv.FormatInt(offset, 10)},
		"job": {strconv.Itoa(int(a.Job))}, "number": {strconv.Itoa(a.Number)}}
	return h.call(ctx, http.MethodGet, "/result", query, nil)
}

func (h *httpWorker) end(ctx context.Context, boot string, epoch int64) error {
	query := url.Values{"boot": {boot}, "epoch": {strconv.FormatInt(epoch, 10)}}
	_, err := h.call(ctx, http.MethodPost, "/end", query, nil)
	h.client.CloseIdleConnections()
	return err
}
