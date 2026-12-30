// SPDX-License-Identifier: GPL-2.0-only
// What the coordinator (ultravm run) and the workers on other machines say to each other.
//
// The network may lose any message, delay it for minutes, or deliver it after a later one. Either
// side may crash and come back. These rules make that harmless:
//
//   - A request has the complete list of what should be on the worker, not the changes. Whoever
//     misses one learns everything from the next. A sequence number tells old ones from new ones.
//   - A worker may only run jobs while it has a lease. When that ends, it ends its VMs without
//     being told. The coordinator gives jobs to others only after that must have happened. So there
//     is never more than one VM for a job.
//   - The clocks of the machines do not have to agree. A worker says what its own clock shows, the
//     coordinator repeats that in its next request, and the lease counts from there. So a request
//     that was on its way for long gives a lease that is already over, instead of a new one.
//   - Each run of a worker has a random name, its boot. After a crash that is a new one, and the
//     coordinator knows that nothing is running any more.
//   - Each run of the coordinator has a higher epoch than the one before. Workers ignore old ones.

package main

import (
	"context"
	"errors"
	"time"
)

const protocolVersion = 2

// chunkSize limits how much a request transfers, so that a slow connection makes progress.
const chunkSize = 2 << 20

// attempt is a job on its way to a result. Each time that a machine gets it, the number goes up.
type attempt struct {
	Job    job `json:"job"`
	Number int `json:"number"`
}

type helloRequest struct {
	Version     int           `json:"version"`
	Epoch       int64         `json:"epoch"`
	Plan        *swarm        `json:"plan"`
	Lease       time.Duration `json:"lease"`
	InputSize   int64         `json:"input_size"` // of the archive for -i. 0: none
	InputSHA256 string        `json:"input_sha256"`
}

type helloReply struct {
	Boot      string        `json:"boot"`
	Now       time.Duration `json:"now"` // on the clock of the worker
	HasInput  int64         `json:"has_input"`
	Processor int           `json:"processors"`
}

type syncRequest struct {
	Boot     string        `json:"boot"`
	Epoch    int64         `json:"epoch"`
	Sequence int64         `json:"sequence"`
	Echo     time.Duration `json:"echo"` // the last Now that the coordinator has received
	Wanted   []attempt     `json:"wanted"`
	Wait     time.Duration `json:"wait"` // for news, before replying
	// What is no news, because the coordinator knows it already
	KnownDone  []attempt `json:"known_done"`
	KnownReady bool      `json:"known_ready"`
}

type attemptStatus struct {
	attempt
	Done   bool   `json:"done"`
	Result event  `json:"result"`
	Size   int64  `json:"size"` // of the archive with its results
	SHA256 string `json:"sha256"`
}

type syncReply struct {
	Now      time.Duration   `json:"now"`
	Ready    bool            `json:"ready"`   // has tried the image
	Problem  string          `json:"problem"` // why it will never be ready
	Attempts []attemptStatus `json:"attempts"`
}

// Errors that a worker replies with. All others mean that we do not know what has arrived.
var (
	errOtherBoot = errors.New("the worker was started again")
	errOutdated  = errors.New("the request is too old")
	errGone      = errors.New("the worker does not have that")
	errRefused   = errors.New("the worker refuses")
)

// workerAPI is a worker, as seen by the coordinator. All of it can be repeated without harm.
type workerAPI interface {
	hello(ctx context.Context, request helloRequest) (helloReply, error)
	sync(ctx context.Context, request syncRequest) (syncReply, error)
	// putInput adds to the archive. Nothing happens if it does not have this size now.
	putInput(ctx context.Context, boot string, offset int64, data []byte) error
	// readResult returns up to chunkSize bytes.
	readResult(ctx context.Context, boot string, a attempt, offset int64) ([]byte, error)
	// end makes the worker stop everything and forget the swarm. Without an error, nothing is
	// running there any more.
	end(ctx context.Context, boot string, epoch int64) error
}
