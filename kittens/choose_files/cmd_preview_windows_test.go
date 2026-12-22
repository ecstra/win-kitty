//go:build windows

package choose_files

import (
	"os"
	"path/filepath"
	"testing"
)

// cmd.exe runs a preview command that is a .cmd file, and would run what
// follows an & in the name of the file to preview.
func TestCmdPreviewOfAFileNamedLikeACommand(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	t.Setenv("PATH", dir+";"+os.Getenv("PATH"))
	script := filepath.Join(dir, "preview.cmd")
	for path, text := range map[string]string{
		script:                         `@echo {"title_extra":"shown","lines":[]}>"%~dp0out.json"` + "\n@type \"%~dp0out.json\"\n@echo %1>\"%~dp0arg.txt\"\n",
		filepath.Join(dir, "tool.cmd"): "@echo ran>\"%~dp0ran.txt\"\n",
	} {
		if err := os.WriteFile(path, []byte(text), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	name := "x&tool&.txt"
	_, mi, _, err := cmd_renderer{cmdline: []string{script}}.Render(name)
	if _, serr := os.Stat(filepath.Join(dir, "ran.txt")); serr == nil {
		t.Fatal("the name of the file ran a program")
	}
	if err != nil {
		t.Fatal(err)
	}
	if r := mi.custom.(*CmdResult); r.TitleExtra != "shown" {
		t.Fatalf("unexpected result: %#v", r)
	}
	if arg, err := os.ReadFile(filepath.Join(dir, "arg.txt")); err != nil || string(arg) != `"`+name+"\"\r\n" {
		t.Fatalf("the script got %#v, %v", string(arg), err)
	}
}
