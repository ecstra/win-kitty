//go:build windows

package utils

import (
	"encoding/json"
	"os"
	"os/exec"
	"path/filepath"
	"slices"
	"strings"
	"testing"
	"unsafe"

	"golang.org/x/sys/windows"
)

const print_args_env_var = "KITTY_TEST_PRINT_ARGS"

func init() {
	// This test program stands in for the one a script hands its arguments to.
	// It reads them as programs written in C do, where Go would end an argument
	// early at a doubled quote.
	if os.Getenv(print_args_env_var) != "" {
		ucrt := windows.NewLazySystemDLL("ucrtbase.dll")
		_, _, _ = ucrt.NewProc("_configure_wide_argv").Call(1) // 1 leaves wildcards alone
		argc, _, _ := ucrt.NewProc("__p___argc").Call()
		argv, _, _ := ucrt.NewProc("__p___wargv").Call()
		args := []string{}
		for _, arg := range unsafe.Slice(*(***uint16)(unsafe.Pointer(argv)), *(*int32)(unsafe.Pointer(argc)))[1:] {
			args = append(args, windows.UTF16PtrToString(arg))
		}
		_ = json.NewEncoder(os.Stdout).Encode(args)
		os.Exit(0)
	}
}

// cmd.exe, which runs .cmd and .bat files, reads & | < > ^ and % in their
// arguments as its own.
func TestBatchFilesGetTheirArgumentsWhole(t *testing.T) {
	dir := filepath.Join(t.TempDir(), "a b & 100% c")
	if err := os.Mkdir(dir, 0o755); err != nil {
		t.Fatal(err)
	}
	t.Setenv("PATH", dir+";"+os.Getenv("PATH"))
	script, ran, plain := filepath.Join(dir, "ed.cmd"), filepath.Join(dir, "ran.txt"), filepath.Join(dir, "plain.txt")
	body := `@if "%1"=="--goto" echo plain>"%~dp0plain.txt"` + "\n" + `@"` + os.Args[0] + `" %*` + "\n"
	for path, text := range map[string]string{script: body, filepath.Join(dir, "tool.cmd"): "@echo ran>\"%~dp0ran.txt\"\n"} {
		if err := os.WriteFile(path, []byte(text), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	names := []string{
		"--goto", "notes.txt", "x&tool&.txt", "a b&tool&c.txt", "x|tool", "x^&tool", "%PATH%.txt", "100%.txt", "%cd:~,1%",
		`a"b&tool&"c`, `"&tool&"`, `\"&tool&"`, `a\\"b`, `ends\`, `a b\`, "", ">f", "!PATH!", "it's (x).txt", "k=v,w;x",
		"Données 日本 🐱.txt", "a\u00a0b", "+12",
	}
	// VS Code's bin/code is how people name its code.cmd
	without_extension := strings.TrimSuffix(script, ".cmd")
	for _, path := range []string{script, script + ".", without_extension, filepath.ToSlash(without_extension)} {
		c := exec.Command(path, names...)
		c.Dir = dir
		c.Env = append(os.Environ(), print_args_env_var+"=1")
		QuoteForBatchFile(c)
		out, err := c.Output()
		if _, serr := os.Stat(ran); serr == nil {
			t.Fatalf("%s: a name ran a program", path)
		}
		if err != nil {
			t.Fatalf("%s: %v", path, err)
		}
		var got []string
		if err = json.Unmarshal(out, &got); err != nil {
			t.Fatalf("%s: %v in %s", path, err, out)
		}
		if !slices.Equal(got, names) {
			t.Fatalf("%s got other arguments:\n%#v\n%#v", path, got, names)
		}
		if err = os.Remove(plain); err != nil {
			t.Fatalf("%s: a plain argument had quotes", path)
		}
	}

	for _, arg := range []string{"a\ntool", "a\r\ntool", "a\rtool"} {
		c := exec.Command(script, arg)
		QuoteForBatchFile(c)
		if err := c.Run(); err == nil || !strings.Contains(err.Error(), "line break") {
			t.Fatalf("%#v was not refused: %v", arg, err)
		}
	}
	for _, arg := range []string{strings.Repeat("x", 8200), strings.Repeat("%E3%81%82", 300), strings.Repeat("🐱", 4100)} {
		c := exec.Command(script, arg)
		QuoteForBatchFile(c)
		if err := c.Run(); err == nil || !strings.Contains(err.Error(), "too long for a .cmd or .bat file") {
			t.Fatalf("an argument cmd.exe has no room for was not refused: %v", err)
		}
	}
	c := exec.Command(filepath.Join(dir, "missing.cmd"), "x")
	QuoteForBatchFile(c)
	if err := c.Run(); !os.IsNotExist(err) {
		t.Fatalf("a missing script does not say so: %v", err)
	}
	c = exec.Command(os.Args[0], "x&tool&.txt")
	QuoteForBatchFile(c)
	if c.Path != os.Args[0] || c.SysProcAttr != nil {
		t.Fatalf("a program that is no script was changed: %#v", c)
	}
}
