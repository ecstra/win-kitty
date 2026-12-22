// License: GPLv3 Copyright: 2026, Kovid Goyal, <kovid at kovidgoyal.net>

package ssh

import (
	"fmt"
	"os/exec"
	"strings"
	"testing"
)

var _ = fmt.Print

func TestAskpassAnswersOnlyForItsOwnServer(t *testing.T) {
	direct := "user me\nhostname target.example\nport 22\n"
	jump := direct + "proxyjump jumper@jump.example\n"
	for _, tc := range []struct {
		name, config, prompt string
		expected             bool
	}{
		{"password", direct, "me@target.example's password: ", true},
		{"password through a jump host", jump, "me@target.example's password: ", true},
		{"password of the jump host", jump, "jumper@jump.example's password: ", false},
		{"other user on the same server", jump, "jumper@target.example's password: ", false},
		{"keyboard interactive", jump, "(me@target.example) Verification code: ", true},
		{"keyboard interactive of the jump host", jump, "(jumper@jump.example) Password: ", false},
		{"jump host that names the target in its own text", jump, "(jumper@jump.example) me@target.example's password: ", false},
		{"names nobody", direct, "Password: ", true},
		{"names nobody, through a jump host", jump, "Password: ", false},
		{"names nobody, through a command", direct + "proxycommand nc %h %p\n", "Password: ", false},
		{"no proxy at all", direct + "proxycommand none\n", "Password: ", true},
		{"key alias", direct + "hostkeyalias Known\n", "me@Known's password: ", true},
		{"key alias, but the host is named", direct + "hostkeyalias Known\n", "me@target.example's password: ", false},
		{"user with an @", "user me@corp\nhostname target.example\n", "me@corp@target.example's password: ", true},
		{"long user, which ssh cuts", "user " + strings.Repeat("u", 40) + "\nhostname target.example\n", strings.Repeat("u", 30) + "@target.example's password: ", true},
	} {
		if actual := parse_prompt_target(tc.config).is_asked_for_by(tc.prompt); actual != tc.expected {
			t.Fatalf("%s: %#v answered: %v instead of %v", tc.name, tc.prompt, actual, tc.expected)
		}
	}
}

func TestAskpassLearnsItsServerFromSSH(t *testing.T) {
	if _, err := exec.LookPath(SSHExe()); err != nil {
		t.Skip("no ssh")
	}
	args := []string{"-F", "none", "-J", "jumper@jump.example", "-o", "HostName=Real.Example", "-l", "me", "alias"}
	target, err := prompt_target_from_ssh(args)
	if err != nil {
		t.Fatal(err)
	}
	for prompt, expected := range map[string]bool{
		"me@real.example's password: ":     true,
		"jumper@jump.example's password: ": false,
		"Password: ":                       false,
	} {
		if actual := target.is_asked_for_by(prompt); actual != expected {
			t.Fatalf("%#v answered: %v instead of %v by %#v", prompt, actual, expected, target)
		}
	}
}
