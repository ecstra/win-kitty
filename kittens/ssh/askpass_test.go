// License: GPLv3 Copyright: 2026, Kovid Goyal, <kovid at kovidgoyal.net>

package ssh

import (
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"slices"
	"testing"
)

var _ = fmt.Print

func TestAskpassKnowsItsOwnSSH(t *testing.T) {
	own := []string{"-o", "RemoteCommand=none", "-F", "my config", "-t", "--", "me@dev"}
	for _, tc := range []struct {
		name     string
		cmdline  []string
		expected bool
	}{
		{"as started", []string{"ssh", "-o", "RemoteCommand=none", "-F", "my config", "-t", "--", "me@dev", "exec", "sh"}, true},
		{"sharing a connection", []string{"ssh", "-o", "RemoteCommand=none", "-F", "my config", "-t", "-o", "ControlMaster=auto", "-N", "-f", "--", "me@dev"}, true},
		{"through a wrapper", []string{"/bin/sh", "/usr/local/bin/ssh", "-v", "-o", "RemoteCommand=none", "-F", "my config", "-t", "--", "me@dev"}, true},
		{"for ProxyJump", []string{"ssh", "-l", "me", "-F", "my config", "-W", "[127.0.0.1]:2202", "jumpbox"}, false},
		{"for ProxyCommand", []string{"ssh", "-F", "my config", "-W", "127.0.0.1:2202", "jumpbox"}, false},
		{"for ProxyCommand with the same options", []string{"ssh", "-o", "RemoteCommand=none", "-F", "my config", "-t", "-W", "127.0.0.1:2202", "--", "jumpbox"}, false},
		{"to another server", []string{"ssh", "-o", "RemoteCommand=none", "-F", "my config", "-t", "--", "me@other"}, false},
		{"destination before the options", []string{"--", "me@dev", "-o", "RemoteCommand=none", "-F", "my config", "-t"}, false},
		{"not readable", nil, false},
	} {
		if actual := is_own_ssh(tc.cmdline, own); actual != tc.expected {
			t.Fatalf("%s: %#v is own: %v instead of %v", tc.name, tc.cmdline, actual, tc.expected)
		}
	}
	if is_own_ssh([]string{"ssh", "--", "me@dev"}, nil) {
		t.Fatalf("matched with nothing to match")
	}
}

func TestAskpassKnowsEverySSHTheKittenStarts(t *testing.T) {
	sharing := []string{"-o", "ControlMaster=auto", "-o", "ControlPath=/run/kssh"}
	for _, ssh_args := range [][]string{nil, {"-p", "2202"}, {"-J", "jumpbox", "-F", "my config"}} {
		for _, has_remote_args := range []bool{false, true} {
			cmd, insertion_point, own := ssh_command(ssh_args, "me@dev", has_remote_args)
			shared := slices.Insert(slices.Clone(cmd), insertion_point, sharing...)
			master := slices.Concat(cmd[:insertion_point], sharing, []string{"-N", "-f", "--", "me@dev"})
			for _, started := range [][]string{cmd, shared, master, append(slices.Clone(shared), "exec", "sh", "-c", "script")} {
				if !is_own_ssh(started, own) {
					t.Fatalf("%#v is not known by %#v", started, own)
				}
			}
			for _, jump := range [][]string{{SSHExe(), "-W", "[dev]:22", "jumpbox"}, append([]string{SSHExe(), "-W", "dev:22", "jumpbox"}, ssh_args...)} {
				if is_own_ssh(jump, own) {
					t.Fatalf("%#v is taken for the kitten's own by %#v", jump, own)
				}
			}
		}
	}
}

func TestAskpassHandsOutSavedAnswers(t *testing.T) {
	for _, name := range []string{"SSH_ASKPASS", "SSH_ASKPASS_REQUIRE", "KITTY_KITTEN_RUN_MODULE", "KITTY_SSH_ASKPASS_HOST", "KITTY_SSH_ASKPASS_USER", "KITTY_SSH_ASKPASS_OVERRIDES", "KITTY_SSH_ASKPASS_SSH_ARGS"} {
		t.Setenv(name, "")
	}
	overrides, _, err := parse_kitten_args([]string{"--kitten", "password=text:made-up", "--kitten", "totp_secret=text:JBSWY3DPEHPK3PXP"}, "me", "dev")
	if err != nil {
		t.Fatal(err)
	}
	own := []string{"-o", "RemoteCommand=none", "-J", "jumpbox", "--", "me@dev"}
	set_askpass("dev", "me", overrides, own)
	defer func(orig func() []string) { asking_command_line = orig }(asking_command_line)
	check := func(asked_by []string, prompt string, expected_length int) {
		t.Helper()
		asking_command_line = func() []string { return asked_by }
		answer, err := saved_answer(prompt)
		if err != nil {
			t.Fatal(err)
		}
		if len(answer) != expected_length {
			t.Fatalf("%#v from %#v answered: %#v", prompt, asked_by, answer)
		}
	}
	ours, jump := append([]string{"ssh"}, own...), []string{"ssh", "-W", "[127.0.0.1]:2202", "jumpbox"}
	// Whatever a prompt says, who asks decides
	for _, prompt := range []string{"me@127.0.0.1's password: ", "(me@127.0.0.1) Password: ", "Password: "} {
		check(ours, prompt, len("made-up"))
		check(jump, prompt, 0)
		check(nil, prompt, 0)
	}
	check(ours, "(me@127.0.0.1) Verification code: ", 6)
	check(jump, "(me@127.0.0.1) Verification code: ", 0)
	check(ours, "Enter passphrase for key: ", 0)
}

func TestAskpassReadsWhoAsks(t *testing.T) {
	// Runs itself, so that its parent is a program whose arguments it knows
	if os.Getenv("KITTY_TEST_WHO_ASKS") == "1" {
		if !is_asked_by_own_ssh() {
			t.Fatalf("did not know its parent: %#v by: %s", asking_command_line(), os.Getenv("KITTY_SSH_ASKPASS_SSH_ARGS"))
		}
		return
	}
	run := func(own []string) error {
		encoded, _ := json.Marshal(own)
		c := exec.Command(os.Args[0], "-test.run=^TestAskpassReadsWhoAsks$")
		c.Env = append(os.Environ(), "KITTY_TEST_WHO_ASKS=1", "KITTY_SSH_ASKPASS_SSH_ARGS="+string(encoded))
		output, err := c.CombinedOutput()
		if err != nil {
			return fmt.Errorf("%w: %s", err, output)
		}
		return nil
	}
	args := os.Args
	if len(args) < 4 {
		t.Skip("started with too few arguments to tell")
	}
	if err := run(args[len(args)-3:]); err != nil {
		t.Fatal(err)
	}
	if err := run([]string{args[len(args)-2], "--", "another server"}); err == nil {
		t.Fatal("took its parent for another program")
	}
}
