//go:build windows

package diff

import (
	"os"
	"path/filepath"
	"testing"
)

// cmd.exe runs a diff command that is a .cmd file, and would run what follows
// an & in the name of a file to compare.
func TestDiffCommandOfFilesNamedLikeACommand(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	t.Setenv("PATH", dir+";"+os.Getenv("PATH"))
	script, a, b := filepath.Join(dir, "differ.cmd"), "a&tool&.txt", "b&tool&.txt"
	for path, text := range map[string]string{
		script: "@echo %1 %2\n", filepath.Join(dir, "tool.cmd"): "@echo ran>\"%~dp0ran.txt\"\n", a: "a", b: "b",
	} {
		if err := os.WriteFile(path, []byte(text), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	before := diff_cmd
	defer func() { diff_cmd = before }()
	diff_cmd = []string{script}
	_, _, out, err := run_diff(a, b, 3)
	if _, serr := os.Stat(filepath.Join(dir, "ran.txt")); serr == nil {
		t.Fatal("the name of a file ran a program")
	}
	if expected := `"` + a + `" "` + b + "\"\r\n"; err != nil || out != expected {
		t.Fatalf("the script got %#v instead of %#v, %v", out, expected, err)
	}
}
