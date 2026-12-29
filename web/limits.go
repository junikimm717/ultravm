// SPDX-License-Identifier: GPL-2.0-only
// This file decides who may start another VM.

package main

import (
	"net/http"
	"net/netip"
	"sync"
	"time"
)

type limits struct {
	total, perClient int
	duration, idle   time.Duration
	grace            time.Duration // for which a VM waits for a visitor to reconnect
}

// defaultCapacity is how many VMs fit, if each uses all the memory that it may.
func defaultCapacity(availableMiB, vmMiB int) int {
	return min(max(availableMiB*7/10/vmMiB, 1), 100)
}

const allInUse = "All computers are in use right now. Please try again in a few minutes."

// guests counts the VMs that are running.
type guests struct {
	limits    limits
	mutex     sync.Mutex
	total     int
	perClient map[string]int
}

func newGuests(l limits) *guests {
	return &guests{limits: l, perClient: map[string]int{}}
}

// admit returns a function to call when the VM has ended, or a refusal for the visitor.
func (g *guests) admit(client string) (leave func(), refusal string) {
	g.mutex.Lock()
	defer g.mutex.Unlock()
	if g.perClient[client] >= g.limits.perClient {
		return nil, "You already have several computers open. Close one of them first."
	}
	if g.total >= g.limits.total {
		return nil, allInUse
	}
	g.total++
	g.perClient[client]++
	return func() {
		g.mutex.Lock()
		defer g.mutex.Unlock()
		g.total--
		g.perClient[client]--
		if g.perClient[client] == 0 {
			delete(g.perClient, client)
		}
	}, ""
}

// clientOf tells visitors apart. The header is only to be trusted if a proxy always sets it.
func clientOf(request *http.Request, header string) string {
	address := request.Header.Get(header)
	if header == "" || address == "" {
		port, err := netip.ParseAddrPort(request.RemoteAddr)
		if err != nil {
			return request.RemoteAddr
		}
		address = port.Addr().String()
	}
	parsed, err := netip.ParseAddr(address)
	if err != nil {
		return "unknown"
	}
	parsed = parsed.Unmap()
	if parsed.Is4() {
		return parsed.String()
	}
	// A single IPv6 user usually has a whole network of this size
	network, _ := parsed.WithZone("").Prefix(64)
	return network.String()
}
