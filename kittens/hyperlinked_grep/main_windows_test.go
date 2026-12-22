//go:build windows

package hyperlinked_grep

import (
	"os"
	"path/filepath"
	"testing"
)

// cmd.exe runs an rg that is a .cmd file, and would run what follows a | in the
// pattern or an & in the name of a file.
func TestRgAsABatchFileGetsItsArgumentsWhole(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	t.Setenv("PATH", dir+";"+os.Getenv("PATH"))
	for name, text := range map[string]string{
		"rg.cmd":   "@if \"%1\"==\"--help\" type \"%~dp0help.txt\"&exit /b\n@echo %3 %4>\"%~dp0args.txt\"\n",
		"help.txt": "OPTIONS:\n    -i, --ignore-case\n",
		"tool.cmd": "@echo ran>\"%~dp0ran.txt\"\n",
	} {
		if err := os.WriteFile(filepath.Join(dir, name), []byte(text), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	_, err := main(nil, nil, []string{"foo|tool", "x&tool&.txt"})
	if _, serr := os.Stat(filepath.Join(dir, "ran.txt")); serr == nil {
		t.Fatal("an argument ran a program")
	}
	if err != nil {
		t.Fatal(err)
	}
	if args, err := os.ReadFile(filepath.Join(dir, "args.txt")); err != nil || string(args) != "\"foo|tool\" \"x&tool&.txt\"\r\n" {
		t.Fatalf("rg got %#v, %v", string(args), err)
	}
}
