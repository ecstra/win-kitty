//go:build !windows

package utils

import "os/exec"

// Only Windows has .cmd and .bat files, which need their arguments quoted.
func Command(name string, args ...string) *exec.Cmd { return exec.Command(name, args...) }
