// License: GPLv3 Copyright: 2023, Kovid Goyal, <kovid at kovidgoyal.net>

package ssh

import (
	"crypto/hmac"
	"crypto/sha1"
	"encoding/base32"
	"encoding/binary"
	"encoding/json"
	"fmt"
	"os"
	"slices"
	"strings"
	"time"

	shm "github.com/kovidgoyal/go-shm/v2"
	"github.com/kovidgoyal/kitty/tools/cli"
	"github.com/kovidgoyal/kitty/tools/tty"
	"github.com/shirou/gopsutil/v4/process"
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

var asking_command_line = func() (ans []string) {
	if p, err := process.NewProcess(int32(os.Getppid())); err == nil {
		ans, _ = p.CmdlineSlice()
	}
	return
}

// Whether cmdline is that of an ssh the kitten started. own holds the options
// every one of those has, then "--" and the destination.
func is_own_ssh(cmdline, own []string) bool {
	if len(own) < 3 {
		return false
	}
	options, destination := own[:len(own)-2], own[len(own)-2:]
	after := func(haystack, needle []string) (rest []string, found bool) {
		for i := 0; i+len(needle) <= len(haystack); i++ {
			if slices.Equal(haystack[i:i+len(needle)], needle) {
				return haystack[i+len(needle):], true
			}
		}
		return nil, false
	}
	rest, found := after(cmdline, options)
	if found {
		_, found = after(rest, destination)
	}
	return found
}

// The saved password is only for the server the kitten connects to. For a jump
// host ssh starts another ssh, by ProxyJump or ProxyCommand, which inherits our
// environment and so asks us too. The prompt does not tell the two apart, since
// both servers can go by one name and a server words part of it, but which ssh
// asks does.
func is_asked_by_own_ssh() bool {
	var own []string
	if err := json.Unmarshal([]byte(os.Getenv("KITTY_SSH_ASKPASS_SSH_ARGS")), &own); err != nil {
		return false
	}
	return is_own_ssh(asking_command_line(), own)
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
	if (!use_password && !use_otp) || !is_asked_by_own_ssh() {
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
