// SPDX-License-Identifier: GPL-2.0-only
// ultravm runs a swarm: many independent jobs, each in a new VM. This is its command line.

package main

import (
	"errors"
	"flag"
	"fmt"
	"io"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

// Exit statuses. fvm uses the last one in the same way.
const (
	allSucceeded  = 0
	someDidNot    = 1
	ultravmFailed = 125
)

const usage = `usage: ultravm COMMAND ...

Runs many jobs at once, each in a new VM that is thrown away afterwards, and collects the results.

  ultravm run [OPTIONS] IMAGE -- COMMAND...   run a swarm, until all of its jobs have ended
  ultravm show DIR                            how far it is, and what has failed
  ultravm resume DIR                          run what is missing after it was stopped
  ultravm stop DIR                            end it, with all of its VMs
  ultravm setup MACHINES IMAGE                prepare other machines for run --on

DIR is the directory with the results, from the option --results. For the options of a command:
ultravm COMMAND --help

Exit status of run and resume: 0 if all jobs succeeded, 1 if not, 125 if ultravm failed.
`

const runUsage = `usage: ultravm run (--count N | --each FILE) --results DIR [OPTIONS]
                   IMAGE -- COMMAND...

Runs the command once for each job. In the command and in -i, {} stands for the job's input: its
line of FILE, or else its number. The command also finds them in $ULTRAVM_INPUT and $ULTRAVM_JOB.

  ultravm run --count 100 --results tries -i . dev -- ./try.sh {}
  ultravm run --each seeds.txt --results out -i . -o /work/log dev -- make SEED={}

DIR gets a directory for each job, such as 0001, with its output in the files out and err, and what
-o has copied in the directory files. jobs.jsonl has a line for each start and end of a job.

`

type command struct {
	name string
	run  func(arguments []string) (int, error)
}

var commands = []command{
	{"run", runCommand}, {"resume", resumeCommand}, {"show", showCommand}, {"stop", stopCommand},
	{"setup", setupCommand},
	// Not in the help: the coordinator calls them on other machines
	{"connect", connectCommand}, {"worker", workerCommand},
	{"leash", leashCommand},
}

// showHelp is a variable for complete.go, which wants the flags and not the text.
var showHelp = func(flags *flag.FlagSet, usage string) {
	fmt.Fprint(flags.Output(), usage)
	flags.PrintDefaults()
}

func newFlags(name, usage string) *flag.FlagSet {
	flags := flag.NewFlagSet(name, flag.ContinueOnError)
	flags.Usage = func() { showHelp(flags, usage) }
	return flags
}

func defineRunFlags(flags *flag.FlagSet, s *swarm, count *int, each *string) {
	flags.IntVar(count, "count", 0, "run this many `jobs`")
	flags.StringVar(each, "each", "", "run a job for each line of this `file`; - for stdin")
	flags.StringVar(&s.directory, "results", "", "new `directory` for the results")
	flags.IntVar(&s.AtOnce, "j", 0, "how many `jobs` run at once, on each machine (default: the "+
		"number of\nits processors). More only helps if they often wait for something")
	flags.Func("on", "run the jobs on these `machines` instead of this one, such as a,user@b.\n"+
		"See: ultravm setup --help. local is this one",
		func(machines string) error {
			s.Machines = append(s.Machines, strings.Split(machines, ",")...)
			return nil
		})
	flags.Float64Var(&s.Lease, "lease", defaultLease.Seconds(), "with --on: after so many "+
		"`seconds` without contact, a machine ends\nits jobs, and others get them")
	flags.IntVar(&s.Tries, "tries", defaultTries, "with --on: give a job up after it was lost so "+
		"many `times`")
	flags.Float64Var(&s.TimeLimit, "t", 600, "end a job after this many `seconds`; 0: never")
	flags.StringVar(&s.Input, "i", "", "copy the contents of this `directory` into each VM")
	flags.StringVar(&s.Output, "o", "", "copy this `directory` of each VM to the results")
	flags.StringVar(&s.Directory, "w", "", "`directory` of the VM to run the command in\n"+
		"(default with -i: /work)")
	flags.StringVar(&s.Network, "n", "", "`network` for each VM, such as user, for the internet.\n"+
		"Without this they have none. See: fvm run --help")
	flags.Func("allow", "let the VMs reach this `server` on the internet, and nothing else;\n"+
		"can be repeated. See: fvm run --help",
		func(server string) error {
			s.Allowed = append(s.Allowed, server)
			return nil
		})
	flags.StringVar(&s.DiskWrites, "q", "", "how many `MiB` each VM may write to its disk")
	flags.Int64Var(&s.OutputLimit, "max-output", 100,
		"keep this many `MiB` of what a job prints, and drop the rest")
	flags.Func("e", "set an environment variable, `NAME=VALUE`; can be repeated",
		func(variable string) error {
			s.Variables = append(s.Variables, variable)
			return nil
		})
}

func runCommand(arguments []string) (int, error) {
	var s swarm
	var count int
	var each string
	flags := newFlags("run", runUsage)
	defineRunFlags(flags, &s, &count, &each)
	asJSON := flags.Bool("json", false, "print the results as JSON at the end")
	if err := flags.Parse(arguments); err != nil {
		return ultravmFailed, err
	}
	s.Image = flags.Arg(0)
	if flags.NArg() > 1 {
		s.Command = flags.Args()[1:]
		if s.Command[0] == "--" {
			s.Command = s.Command[1:]
		}
	}
	if err := s.fillIn(count, each, os.Stdin); err != nil {
		return ultravmFailed, err
	}
	fvm, image, err := s.prepareImage() // before there is a directory that nobody needs
	defer image.release()
	if err == nil {
		err = s.create()
	}
	if err != nil {
		return ultravmFailed, err
	}
	everything := func(jobState) bool { return true }
	return runJobs(fvm, &s, everything, *asJSON)
}

func resumeCommand(arguments []string) (int, error) {
	flags := newFlags("resume", "usage: ultravm resume [OPTIONS] DIR\n\nRuns the jobs that were "+
		"stopped, had not started, or could not run. Keeps the results of the others.\n\n")
	failed := flags.Bool("failed", false, "also run those again that failed or took too long")
	atOnce := flags.Int("j", 0, "how many `jobs` run at once (default: as before)")
	on := flags.String("on", "", "use these `machines` (default: as before)")
	asJSON := flags.Bool("json", false, "print the results as JSON at the end")
	s, err := parseAndLoad(flags, arguments)
	if err != nil {
		return ultravmFailed, err
	}
	if *atOnce > 0 {
		s.AtOnce = *atOnce
	}
	if *on != "" {
		s.Machines = strings.Split(*on, ",")
	}
	if err := s.checkMachines(); err != nil {
		return ultravmFailed, err
	}
	fvm, image, err := s.prepareImage()
	defer image.release()
	if err != nil {
		return ultravmFailed, err
	}
	isMissing := func(state jobState) bool {
		isOver := state == succeeded || state == failedState || state == timedOut
		return !isOver || (*failed && state != succeeded)
	}
	return runJobs(fvm, s, isMissing, *asJSON)
}

func showCommand(arguments []string) (int, error) {
	flags := newFlags("show", "usage: ultravm show [--json] DIR\n\nAlso works while the swarm is "+
		"running.\n\n")
	asJSON := flags.Bool("json", false, "print everything as JSON, with one entry for each job")
	s, err := parseAndLoad(flags, arguments)
	if err != nil {
		return ultravmFailed, err
	}
	summary, err := s.summarize()
	if err != nil {
		return ultravmFailed, err
	}
	return allSucceeded, summary.print(os.Stdout, *asJSON)
}

func stopCommand(arguments []string) (int, error) {
	s, err := parseAndLoad(newFlags("stop", "usage: ultravm stop DIR\n\nEnds the swarm and its "+
		"VMs. The results of finished jobs stay, and resume continues.\n"), arguments)
	if err != nil {
		return ultravmFailed, err
	}
	return allSucceeded, s.stop()
}

func parseAndLoad(flags *flag.FlagSet, arguments []string) (*swarm, error) {
	if err := flags.Parse(arguments); err != nil {
		return nil, err
	}
	if flags.NArg() != 1 {
		return nil, fmt.Errorf("%s needs the directory with the results", flags.Name())
	}
	return loadSwarm(flags.Arg(0))
}

// fvm is installed next to us.
func findFVM() (string, error) {
	program, err := os.Executable()
	if err == nil {
		program, err = filepath.EvalSymlinks(program)
	}
	if err == nil {
		candidate := filepath.Join(filepath.Dir(program), "fvm")
		if _, err := os.Stat(candidate); err == nil {
			return candidate, nil
		}
	}
	found, err := exec.LookPath("fvm")
	if err != nil {
		return "", errors.New("cannot find fvm, neither next to ultravm nor in your PATH")
	}
	return filepath.Abs(found)
}

func main() {
	keepSpawningThread()
	if len(os.Args) < 2 {
		fmt.Fprint(os.Stderr, usage)
		os.Exit(ultravmFailed)
	}
	if os.Args[1] == "--help" || os.Args[1] == "-h" || os.Args[1] == "help" {
		io.WriteString(os.Stdout, usage)
		return
	}
	if os.Args[1] == "complete" { // not in the help: for src/completion/
		complete(os.Stdout, os.Args[2:])
		return
	}
	for _, c := range commands {
		if c.name != os.Args[1] {
			continue
		}
		status, err := c.run(os.Args[2:])
		if errors.Is(err, flag.ErrHelp) {
			return
		}
		if err != nil {
			fmt.Fprintf(os.Stderr, "ultravm: %v\n", err)
			status = ultravmFailed
		}
		os.Exit(status)
	}
	fmt.Fprintf(os.Stderr, "ultravm: there is no command %q (to see all: ultravm --help)\n",
		os.Args[1])
	os.Exit(ultravmFailed)
}
