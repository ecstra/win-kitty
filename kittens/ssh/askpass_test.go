// License: GPLv3 Copyright: 2026, Kovid Goyal, <kovid at kovidgoyal.net>

package ssh

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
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
		{"long user, whole, as current ssh has it", "user " + strings.Repeat("u", 40) + "\nhostname target.example\n", strings.Repeat("u", 40) + "@target.example's password: ", true},
		{"other long user", "user " + strings.Repeat("u", 40) + "\nhostname target.example\n", strings.Repeat("u", 39) + "@target.example's password: ", false},
	} {
		if actual := parse_prompt_target(tc.config).is_asked_for_by(tc.prompt); actual != tc.expected {
			t.Fatalf("%s: %#v answered: %v instead of %v", tc.name, tc.prompt, actual, tc.expected)
		}
	}
}

func TestAskpassLeavesAJumpHostOfTheSameNameToTheUser(t *testing.T) {
	if _, err := exec.LookPath(SSHExe()); err != nil {
		t.Skip("no ssh")
	}
	config := filepath.Join(t.TempDir(), "config")
	if err := os.WriteFile(config, []byte(`
Host dev
  HostName 127.0.0.1
  Port 2202
  ProxyJump jumpbox
Host jumpbox
  HostName 127.0.0.1
  Port 2201
Host node
  HostName node.example
  HostKeyAlias cluster
  ProxyJump gate
Host gate
  HostName gate.example
  HostKeyAlias cluster
Host far
  HostName far.example
  ProxyJump near.example,me@middle
Host middle
  HostName middle.example
  ProxyJump last
Host last
  HostName far.example
Host fine
  HostName fine.example
  ProxyJump other.example:2222
Host *
  User me
`), 0o600); err != nil {
		t.Fatal(err)
	}
	for _, tc := range []struct {
		host, prompt string
		expected     bool
	}{
		{"dev", "me@127.0.0.1's password: ", false},
		{"dev", "(me@127.0.0.1) Password: ", false},
		{"node", "me@cluster's password: ", false},
		{"far", "me@far.example's password: ", false},
		{"fine", "me@fine.example's password: ", true},
		{"jumpbox", "me@127.0.0.1's password: ", true},
	} {
		target, err := prompt_target_from_ssh([]string{"-F", config, "--", tc.host})
		if err != nil {
			t.Fatal(err)
		}
		if actual := target.is_asked_for_by(tc.prompt); actual != tc.expected {
			t.Fatalf("%s: %#v answered: %v instead of %v by %#v", tc.host, tc.prompt, actual, tc.expected, target)
		}
	}
}

func TestAskpassHandsOutSavedAnswers(t *testing.T) {
	if _, err := exec.LookPath(SSHExe()); err != nil {
		t.Skip("no ssh")
	}
	for _, name := range []string{"SSH_ASKPASS", "SSH_ASKPASS_REQUIRE", "KITTY_KITTEN_RUN_MODULE", "KITTY_SSH_ASKPASS_HOST", "KITTY_SSH_ASKPASS_USER", "KITTY_SSH_ASKPASS_OVERRIDES", "KITTY_SSH_ASKPASS_SSH_ARGS"} {
		t.Setenv(name, "")
	}
	overrides, _, err := parse_kitten_args([]string{"--kitten", "password=text:made-up", "--kitten", "totp_secret=text:JBSWY3DPEHPK3PXP"}, "me", "target.example")
	if err != nil {
		t.Fatal(err)
	}
	set_askpass("target.example", "me", overrides, []string{"-F", "none", "-J", "jumper@jump.example", "--", "me@target.example"})
	check := func(prompt string, expected_length int) {
		t.Helper()
		answer, err := saved_answer(prompt)
		if err != nil {
			t.Fatal(err)
		}
		if len(answer) != expected_length {
			t.Fatalf("%#v answered: %#v", prompt, answer)
		}
	}
	check("me@target.example's password: ", len("made-up"))
	check("(me@target.example) Verification code: ", 6)
	check("jumper@jump.example's password: ", 0)
	check("(jumper@jump.example) Verification code: ", 0)
	check("me@target.example, are you sure? ", 0)

	// The first ssh the askpass is used with does not say whose text a prompt is
	defer func(orig func() SSHVersion) { GetSSHVersion = orig }(GetSSHVersion)
	GetSSHVersion = func() SSHVersion { return SSHVersion{Major: 8, Minor: 4} }
	check("me@target.example's password: ", 0)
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
