// SPDX-License-Identifier: GPL-2.0-only
// The image of a swarm. Its name may mean another one tomorrow, or on another machine. So all jobs
// use the ID, and the image is held: fvm does not delete it, even if it has no name any more.

package main

import (
	"bufio"
	"fmt"
	"io"
	"os/exec"
	"regexp"
	"strings"
)

var imageID = regexp.MustCompile(`^[0-9a-f]{12}$`)

// heldImage is a program that holds an image until we close its input, or end.
type heldImage struct {
	id      string
	input   io.Closer
	command *exec.Cmd
}

func holdImage(fvm, workingDir, name string) (*heldImage, error) {
	if strings.Contains(name, "/") || strings.HasSuffix(name, ".snap") {
		return &heldImage{id: name}, nil // a file, which fvm uses as it is
	}
	command := exec.Command(fvm, "image", "hold", name)
	command.Dir = workingDir
	complaints := &lastWords{}
	command.Stderr = complaints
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
	held := &heldImage{input: input, command: command}
	line, _ := bufio.NewReader(output).ReadString('\n')
	held.id = strings.TrimSpace(line)
	if !imageID.MatchString(held.id) {
		held.release()
		return nil, fmt.Errorf("cannot use the image: %s", complaints)
	}
	return held, nil
}

func (h *heldImage) release() {
	if h != nil && h.command != nil {
		h.input.Close()
		h.command.Wait()
	}
}

func (s *swarm) imageToRun() string {
	if s.ImageID != "" {
		return s.ImageID
	}
	return s.Image
}

// prepareImage finds problems that all jobs would have, and decides which image they get. With
// other machines, only the ID: workers find problems themselves. The result may be nil.
func (s *swarm) prepareImage() (fvm string, held *heldImage, err error) {
	onMachines := len(s.Machines) > 0
	if onMachines && imageID.MatchString(s.imageToRun()) {
		s.ImageID = s.imageToRun() // this computer does not need to have it
		return "", nil, nil
	}
	if fvm, err = findFVM(); err != nil {
		return "", nil, err
	}
	if held, err = holdImage(fvm, s.WorkingDir, s.imageToRun()); err != nil {
		if s.ImageID != "" {
			err = fmt.Errorf("%w. The swarm was started with that version of %s, and can only "+
				"go on with it", err, s.Image)
		}
		return "", nil, err
	}
	s.ImageID = held.id
	if !onMachines {
		err = tryImage(fvm, s)
	}
	return fvm, held, err
}
