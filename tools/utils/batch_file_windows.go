//go:build windows

package utils

import (
	"errors"
	"os"
	"os/exec"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"syscall"
	"unicode"

	"golang.org/x/sys/windows"
)

var backslashes_before_quote = sync.OnceValue(func() *regexp.Regexp {
	return regexp.MustCompile(`(\\+)("|\z)`)
})

func quoted_for_cmd(arg string) string {
	// Backslashes count double before a quote. cmd.exe has no way to escape a
	// %, so each is followed by a variable that is always empty.
	arg = backslashes_before_quote().ReplaceAllString(arg, `$1$1$2`)
	return `"` + strings.NewReplacer(`"`, `""`, `%`, `%%cd:~,%`).Replace(arg) + `"`
}

// Hand a .cmd or .bat file its arguments whole. Windows runs these through
// cmd.exe, which reads characters such as & and % in the arguments as its own,
// so a file name could run a program, and Go does not quote for it. See
// batch_file_command_line() in kitty/utils.py, which does the same.
func QuoteForBatchFile(c *exec.Cmd) {
	// Without the trailing dots and spaces Windows drops from a name
	exe, err := filepath.Abs(c.Path)
	if err != nil || c.Err != nil {
		return
	}
	if ext := strings.ToLower(filepath.Ext(exe)); ext != ".cmd" && ext != ".bat" {
		return
	}
	// cmd.exe itself always starts, so leave it to Start() to say a file is missing
	if st, err := os.Stat(exe); err != nil || st.IsDir() {
		return
	}
	line := []string{quoted_for_cmd(exe)}
	for _, arg := range c.Args[min(1, len(c.Args)):] {
		if strings.ContainsAny(arg, "\r\n\x00") {
			c.Err = errors.New("a .cmd or .bat file cannot be given an argument with a line break")
			return
		}
		// A script can compare a plain argument, which quotes would break
		if arg == "" || strings.HasSuffix(arg, `\`) || strings.ContainsFunc(arg, func(r rune) bool {
			return !unicode.IsLetter(r) && !unicode.IsDigit(r) && !strings.ContainsRune(`#$*+-./:?@\_`, r)
		}) {
			arg = quoted_for_cmd(arg)
		}
		line = append(line, arg)
	}
	system_dir, err := windows.GetSystemDirectory()
	if err != nil {
		c.Err = err
		return
	}
	c.Path = filepath.Join(system_dir, "cmd.exe")
	if c.SysProcAttr == nil {
		c.SysProcAttr = &syscall.SysProcAttr{}
	}
	c.SysProcAttr.CmdLine = `"` + c.Path + `" /e:ON /v:OFF /d /c "` + strings.Join(line, " ") + `"`
}
