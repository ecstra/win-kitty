//go:build !windows

package utils

import "os/exec"

// Only Windows has .cmd and .bat files.
func QuoteForBatchFile(c *exec.Cmd) {}
