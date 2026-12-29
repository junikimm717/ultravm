// SPDX-License-Identifier: GPL-2.0-only
// fvm-web serves a web page with a terminal. Every visitor gets a VM of their own, which is thrown
// away when they leave. This file has the command line and the start-up.
package main

import (
	"context"
	"errors"
	"flag"
	"fmt"
	"log"
	"net"
	"net/http"
	"os"
	"os/signal"
	"syscall"
	"time"
)

const usage = `usage: fvm-web [options]
       fvm-web watch [ADDRESS]    see how fast the VMs are for their visitors, and
                              what looks suspicious

Serves a web page with a terminal. Every visitor gets a virtual machine of their own, which is
thrown away when they leave.

It needs the other programs of fvm. It finds them if it is in the same directory, or next to an
unpacked release, or if fvm is installed. Otherwise use -vm-dir. The first start prepares the
image, which can take some minutes.

Options:
`

type options struct {
	listen       string
	vmDirectory  string
	image        string
	imageFile    string
	network      string
	clientHeader string
	telemetry    string
	limits       limits
	diskMiB      int
	heartbeat    time.Duration
}

func parseOptions() options {
	var o options
	flag.StringVar(&o.listen, "listen", "127.0.0.1:8080", "`address` to serve on")
	flag.StringVar(&o.vmDirectory, "vm-dir", os.Getenv("FVM_DIR"),
		"`directory` with fvm: an unpacked release, an installation or the repository\n"+
			"(default: $FVM_DIR, or search)")
	flag.StringVar(&o.image, "image", "playground", "`name` of the image that visitors get")
	flag.StringVar(&o.imageFile, "image-file", "",
		"`file` to import the image from, if it is not there yet")
	flag.StringVar(&o.network, "network", "none",
		"`none`, or user: visitors can use your internet connection, in your name")
	flag.StringVar(&o.clientHeader, "client-header", "",
		"HTTP `header` in which a proxy passes on the visitor's address, such as\n"+
			"CF-Connecting-IP. Without it, all visitors behind a proxy count as one")
	flag.StringVar(&o.telemetry, "telemetry", defaultTelemetryAddress,
		"`address` where programs can read how the VMs perform, one JSON object per line;\n"+
			"empty for none. Whoever can connect can read it, so keep it internal")
	flag.IntVar(&o.limits.total, "max-vms", 0,
		"VMs at the same time (default: as many as fit into 70% of the free memory)")
	flag.IntVar(&o.limits.perClient, "max-vms-per-visitor", 3, "VMs at the same time per address")
	flag.DurationVar(&o.limits.duration, "time-limit", 30*time.Minute, "how long a VM may run")
	flag.DurationVar(&o.limits.idle, "idle-limit", 10*time.Minute,
		"end a VM after this time without a key press")
	flag.DurationVar(&o.limits.grace, "reconnect-limit", 2*time.Minute,
		"how long a VM waits for a visitor whose connection broke")
	flag.IntVar(&o.diskMiB, "disk", 512, "`MiB` that a VM may write to its disk, kept in memory")
	flag.Usage = func() {
		fmt.Fprint(flag.CommandLine.Output(), usage)
		flag.PrintDefaults()
	}
	flag.Parse()
	o.heartbeat = 10 * time.Second // proxies drop connections that seem dead, often after 100 s
	if flag.NArg() > 0 {
		log.Fatalf("unexpected argument %q; fvm-web -h shows the options", flag.Arg(0))
	}
	if err := o.check(); err != nil {
		log.Fatal(err)
	}
	return o
}

func (o *options) check() error {
	switch {
	case o.network != "none" && o.network != "user":
		return errors.New("-network must be none or user")
	case o.limits.total < 0 || o.limits.perClient < 1 || o.diskMiB < 1:
		return errors.New("-max-vms, -max-vms-per-visitor and -disk must be above 0")
	case o.limits.duration < time.Second || o.limits.idle < time.Second ||
		o.limits.grace < time.Second:
		return errors.New("-time-limit, -idle-limit and -reconnect-limit must be at least 1s")
	}
	return nil
}

func run(o options) error {
	installation, err := findInstallation(o.vmDirectory)
	if err != nil {
		return err
	}
	log.Printf("using fvm in %s", installation.directory)
	if err := installation.prepareImage(o.image, o.imageFile); err != nil {
		return err
	}
	vmMiB, err := installation.tryImage(o.image)
	if err != nil {
		return err
	}
	if o.limits.total == 0 {
		o.limits.total = defaultCapacity(availableMiB(), vmMiB+o.diskMiB)
	}
	log.Printf("up to %d VMs at once, each with up to %d MiB of memory and %d MiB of disk writes",
		o.limits.total, vmMiB, o.diskMiB)

	// Everything that a visitor starts ends with this context
	ctx, stop := signal.NotifyContext(context.Background(), os.Interrupt, syscall.SIGTERM)
	defer stop()
	telemetry := newTelemetry(o.limits.total, vmMiB+o.diskMiB)
	go telemetry.sampleWhileWanted(ctx)
	if o.telemetry != "" {
		listener, err := net.Listen("tcp", o.telemetry)
		if err != nil {
			return fmt.Errorf("cannot serve telemetry on %s: %w", o.telemetry, err)
		}
		go telemetry.serve(ctx, listener)
		log.Printf("telemetry: on %s. To see it: fvm-web watch", listener.Addr())
	}
	handler := newHandler(ctx, installation, o, telemetry)
	server := &http.Server{
		Handler:           handler,
		ReadHeaderTimeout: 10 * time.Second,
		IdleTimeout:       2 * time.Minute,
		MaxHeaderBytes:    32 << 10,
	}
	listener, err := net.Listen("tcp", o.listen)
	if err != nil {
		return fmt.Errorf("cannot serve on %s: %w", o.listen, err)
	}
	log.Printf("ready: http://%s", listener.Addr())
	go func() {
		<-ctx.Done()
		server.Close()
	}()
	if err := server.Serve(listener); !errors.Is(err, http.ErrServerClosed) {
		return err
	}
	handler.waitForGoodbyes(3 * time.Second)
	return nil
}

func main() {
	log.SetFlags(log.Ltime)
	if len(os.Args) > 1 && os.Args[1] == "watch" {
		if err := watch(os.Args[2:]); err != nil {
			log.Fatal(err)
		}
		return
	}
	if err := run(parseOptions()); err != nil {
		log.Fatal(err)
	}
}
