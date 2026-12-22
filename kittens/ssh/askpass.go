// License: GPLv3 Copyright: 2023, Kovid Goyal, <kovid at kovidgoyal.net>

package ssh

import (
	"context"
	"crypto/hmac"
	"crypto/sha1"
	"encoding/base32"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"os/exec"
	"slices"
	"strings"
	"time"

	shm "github.com/kovidgoyal/go-shm/v2"
	"github.com/kovidgoyal/kitty/tools/cli"
	"github.com/kovidgoyal/kitty/tools/tty"
)

var _ = fmt.Print

func fatal(err error) int {
	cli.ShowError(err)
	return 1
}

func trigger_ask(name string) int {
	term, err := tty.OpenControllingTerm()
	if err != nil {
		return fatal(err)
	}
	defer term.Close()
	_, err = term.WriteString("\x1bP@kitty-ask|" + name + "\x1b\\")
	if err != nil {
		return fatal(err)
	}
	return 0
}

func isPasswordPrompt(msg string) bool {
	q := strings.ToLower(msg)
	if strings.Contains(q, "passphrase") {
		return false
	}
	return strings.Contains(q, "password")
}

func isOTPPrompt(msg string) bool {
	q := strings.ToLower(msg)
	if strings.Contains(q, "passphrase") {
		return false
	}
	if strings.Contains(q, "verification code") || strings.Contains(q, "one-time password") || strings.Contains(q, "one time password") || strings.Contains(q, "authenticator code") || strings.Contains(q, "authentication code") || strings.Contains(q, "two-factor") || strings.Contains(q, "2fa") || strings.Contains(q, "otp") || strings.Contains(q, "passcode") {
		return true
	}
	return false
}

func generateTOTP(secret string, digits, period int64, t time.Time) (string, error) {
	s := strings.ToUpper(strings.TrimSpace(secret))
	s = strings.ReplaceAll(s, " ", "")
	key, err := base32.StdEncoding.WithPadding(base32.NoPadding).DecodeString(s)
	if err != nil {
		return "", fmt.Errorf("invalid TOTP secret: %w", err)
	}
	counter := uint64(t.Unix() / period)
	var buf [8]byte
	binary.BigEndian.PutUint64(buf[:], counter)
	mac := hmac.New(sha1.New, key)
	_, _ = mac.Write(buf[:])
	sum := mac.Sum(nil)
	off := sum[len(sum)-1] & 0x0f
	code := (uint32(sum[off])&0x7f)<<24 | (uint32(sum[off+1])&0xff)<<16 | (uint32(sum[off+2])&0xff)<<8 | (uint32(sum[off+3]) & 0xff)
	mod := uint32(1)
	for range digits {
		mod *= 10
	}
	val := code % mod
	fmtstr := fmt.Sprintf("%%0%dd", digits)
	return fmt.Sprintf(fmtstr, val), nil
}

// The names ssh uses in its prompts for the server the user is connecting to.
// With ProxyJump a second ssh connects to the jump host. It inherits our
// environment and so asks us too, but the saved password is not for that host.
type prompt_target struct {
	user, host, jump_hosts string
	via_proxy              bool
	// A jump host goes by the same names, on another port or by a shared
	// HostKeyAlias, so a prompt does not tell which of them asks
	shares_names bool
}

func parse_prompt_target(ssh_config string) (ans prompt_target) {
	hostname := ""
	for line := range strings.Lines(ssh_config) {
		key, val, _ := strings.Cut(strings.TrimSpace(line), " ")
		switch key {
		case "user":
			ans.user = val
		case "hostname":
			hostname = val
		case "hostkeyalias":
			ans.host = val
		case "proxyjump", "proxycommand":
			if val != "" && val != "none" {
				ans.via_proxy = true
				if key == "proxyjump" {
					ans.jump_hosts = val
				}
			}
		}
	}
	if ans.host == "" {
		ans.host = hostname
	}
	return
}

func prompt_target_from_ssh(ssh_args []string) (ans prompt_target, err error) {
	ctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
	defer cancel()
	read := func(args ...string) (prompt_target, error) {
		output, err := exec.CommandContext(ctx, SSHExe(), append([]string{"-G"}, args...)...).Output()
		return parse_prompt_target(string(output)), err
	}
	if ans, err = read(ssh_args...); err != nil {
		return
	}
	// The config file is all ssh hands on to the ssh for a jump host
	var config_file []string
	if i := slices.Index(ssh_args, "-F"); i > -1 && i+1 < len(ssh_args) {
		config_file = ssh_args[i : i+2]
	}
	seen := map[string]bool{"": true}
	for pending := strings.Split(ans.jump_hosts, ","); len(pending) > 0; pending = pending[1:] {
		if hop := pending[0]; !seen[hop] {
			seen[hop] = true
			jump, err := read(append(slices.Clone(config_file), "ssh://"+strings.TrimPrefix(hop, "ssh://"))...)
			if err != nil {
				return ans, err
			}
			ans.shares_names = ans.shares_names || (jump.user == ans.user && strings.EqualFold(jump.host, ans.host))
			pending = append(pending, strings.Split(jump.jump_hosts, ",")...)
		}
	}
	return
}

func (self prompt_target) is_asked_for_by(prompt string) bool {
	if self.shares_names {
		return false
	}
	// "(user@host) text of the server" for keyboard interactive, checked first
	// as the text can hold anything, and "user@host's password: " otherwise,
	// where an old ssh cut the user at 30 bytes and the host at 128
	name, found := "", false
	if strings.HasPrefix(prompt, "(") {
		name, _, found = strings.Cut(prompt[1:], ") ")
	} else {
		name, _, found = strings.Cut(prompt, "'s password:")
	}
	at := strings.LastIndex(name, "@")
	if !found || at < 0 {
		return !self.via_proxy
	}
	names := func(user, host string) bool { return name[:at] == user && strings.EqualFold(name[at+1:], host) }
	return names(self.user, self.host) || names(self.user[:min(len(self.user), 30)], self.host[:min(len(self.host), 128)])
}

func is_prompt_for_target(prompt string) bool {
	var ssh_args []string
	if err := json.Unmarshal([]byte(os.Getenv("KITTY_SSH_ASKPASS_SSH_ARGS")), &ssh_args); err != nil {
		return false
	}
	target, err := prompt_target_from_ssh(ssh_args)
	if err != nil {
		return false
	}
	// ssh 8.4 is the first the askpass is forced on, and the only one of those
	// to pass on a server's own text as it is, which a jump host can word as
	// the prompt of the target
	if target.via_proxy && GetSSHVersion() == (SSHVersion{Major: 8, Minor: 4}) {
		return false
	}
	return target.is_asked_for_by(prompt)
}

// The password or one time code from ssh.conf that answers the prompt, if any
func saved_answer(msg string) (string, error) {
	host := os.Getenv("KITTY_SSH_ASKPASS_HOST")
	user := os.Getenv("KITTY_SSH_ASKPASS_USER")
	if host == "" {
		return "", nil
	}
	var overrides []string
	_ = json.Unmarshal([]byte(os.Getenv("KITTY_SSH_ASKPASS_OVERRIDES")), &overrides)
	cfg, _, err := load_config(host, user, overrides)
	if err != nil || cfg == nil {
		return "", nil
	}
	use_password := isPasswordPrompt(msg) && cfg.Password != ""
	use_otp := isOTPPrompt(msg) && cfg.Totp_secret != ""
	if (!use_password && !use_otp) || !is_prompt_for_target(msg) {
		return "", nil
	}
	if err = resolve_secrets(cfg, false); err != nil {
		return "", err
	}
	if use_password && cfg.Password != "" {
		return cfg.Password, nil
	}
	if use_otp && cfg.Totp_secret != "" {
		if code, err := generateTOTP(cfg.Totp_secret, int64(cfg.Totp_digits), int64(cfg.Totp_period), time.Now()); err == nil {
			return code, nil
		}
	}
	return "", nil
}

func RunSSHAskpass() int {
	msg := os.Args[len(os.Args)-1]
	prompt := os.Getenv("SSH_ASKPASS_PROMPT")
	is_confirm := prompt == "confirm"
	q_type := "get_line"
	if is_confirm {
		q_type = "confirm"
	}
	is_fingerprint_check := strings.Contains(msg, "(yes/no/[fingerprint])")

	// Auto-fill from ssh.conf if configured
	if !is_confirm && !is_fingerprint_check {
		if answer, err := saved_answer(msg); err != nil {
			return fatal(err)
		} else if answer != "" {
			fmt.Println(answer)
			return 0
		}
	}
	q := map[string]any{
		"message":     msg,
		"type":        q_type,
		"is_password": !is_fingerprint_check,
	}
	data, err := json.Marshal(q)
	if err != nil {
		return fatal(err)
	}
	data_shm, err := shm.CreateTemp("askpass-*", uint64(len(data)+32))
	if err != nil {
		return fatal(fmt.Errorf("Failed to create SHM file with error: %w", err))
	}
	defer data_shm.Close()
	defer func() { _ = data_shm.Unlink() }()

	data_shm.Slice()[0] = 0
	if err = shm.WriteWithSize(data_shm, data, 1); err != nil {
		return fatal(fmt.Errorf("Failed to write to SHM file with error: %w", err))
	}
	if err = data_shm.Flush(); err != nil {
		return fatal(fmt.Errorf("Failed to flush SHM file with error: %w", err))
	}
	trigger_ask(data_shm.Name())
	for {
		time.Sleep(50 * time.Millisecond)
		if data_shm.Slice()[0] == 1 {
			break
		}
	}
	data, err = shm.ReadWithSize(data_shm, 1)
	if err != nil {
		return fatal(fmt.Errorf("Failed to read from SHM file with error: %w", err))
	}
	response := ""
	if is_confirm {
		var ok bool
		err = json.Unmarshal(data, &ok)
		if err != nil {
			return fatal(fmt.Errorf("Failed to parse response data: %#v with error: %w", string(data), err))
		}
		response = "no"
		if ok {
			response = "yes"
		}
	} else {
		err = json.Unmarshal(data, &response)
		if err != nil {
			return fatal(fmt.Errorf("Failed to parse response data: %#v with error: %w", string(data), err))
		}
		if is_fingerprint_check {
			response = strings.ToLower(response)
			switch response {
			case "y":
				response = "yes"
			case "n":
				response = "no"
			}
		}
	}
	if response != "" {
		fmt.Println(response)
	}
	return 0
}
