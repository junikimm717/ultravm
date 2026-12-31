// SPDX-License-Identifier: GPL-2.0-only
// What can come next on the command line, for the tab completion of the shells. The format is
// that of src/cli/complete.h.

package main

import (
	"errors"
	"flag"
	"fmt"
	"io"
	"os/exec"
	"strings"
)

var descriptions = map[string]string{
	"run":    "Run a swarm of jobs, each in a new VM",
	"show":   "Show how far a swarm is, and what has failed",
	"resume": "Run what is missing after a swarm was stopped",
	"stop":   "End a swarm, with all of its VMs",
	"setup":  "Prepare other machines for run --on",
}

// flagsOf calls the command as if it was asked for its help, which only defines its flags.
func flagsOf(c command) *flag.FlagSet {
	var found *flag.FlagSet
	showHelp = func(flags *flag.FlagSet, _ string) { found = flags }
	if _, err := c.run([]string{"--help"}); !errors.Is(err, flag.ErrHelp) {
		return nil
	}
	return found
}

func offerFlags(out io.Writer, flags *flag.FlagSet) {
	flags.VisitAll(func(f *flag.Flag) {
		dashes := "--"
		if len(f.Name) == 1 {
			dashes = "-"
		}
		_, usage := flag.UnquoteUsage(f)
		fmt.Fprintf(out, "%s%s\t%s\n", dashes, f.Name, strings.ReplaceAll(usage, "\n", " "))
	})
	fmt.Fprintln(out, "--help\tshow what this command does")
}

func hasArgument(f *flag.Flag) bool {
	isSwitch, ok := f.Value.(interface{ IsBoolFlag() bool })
	return !ok || !isSwitch.IsBoolFlag()
}

func offerArgumentOf(out io.Writer, name string) {
	switch name {
	case "each":
		fmt.Fprintln(out, ":files")
	case "i", "results":
		fmt.Fprintln(out, ":directories")
	case "n":
		fmt.Fprintln(out, "user\tthe internet")
	}
}

// Images and setups have the same names for fvm.
func offerImages(out io.Writer) {
	if fvm, err := findFVM(); err == nil {
		command := exec.Command(fvm, "complete", "run", "")
		command.Stdout = out
		command.Run()
	}
}

func offerArgument(out io.Writer, command string, position int) {
	switch {
	case command == "run" && position == 0, command == "setup" && position == 1:
		offerImages(out)
	case command != "run" && command != "setup" && position == 0:
		fmt.Fprintln(out, ":directories")
	}
}

func completeCommand(out io.Writer, c command, words []string) {
	flags := flagsOf(c)
	if flags == nil {
		return
	}
	current, position, expecting := words[len(words)-1], 0, ""
	for _, word := range words[:len(words)-1] {
		if expecting != "" {
			expecting = ""
			continue
		}
		if word == "--" {
			return // what follows is for the VM
		}
		if !strings.HasPrefix(word, "-") {
			position++
			continue
		}
		name := strings.TrimLeft(word, "-")
		if f := flags.Lookup(name); f != nil && hasArgument(f) {
			expecting = name
		}
	}
	switch {
	case expecting != "":
		offerArgumentOf(out, expecting)
	case strings.HasPrefix(current, "-"):
		if position == 0 {
			offerFlags(out, flags)
		}
	default:
		offerArgument(out, c.name, position)
	}
}

func complete(out io.Writer, words []string) {
	for _, c := range commands {
		description, isListed := descriptions[c.name]
		if len(words) == 1 && isListed {
			fmt.Fprintf(out, "%s\t%s\n", c.name, description)
		}
		if len(words) > 1 && isListed && c.name == words[0] {
			completeCommand(out, c, words[1:])
		}
	}
}
