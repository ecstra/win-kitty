//go:build windows

package remote_file

import (
	"os"
	"path/filepath"
	"testing"
)

// cmd.exe runs an editor that is a .cmd file, and would run what follows an &
// in a name the server chose.
func TestEditorOfARemoteFileNamedLikeACommand(t *testing.T) {
	dir := t.TempDir()
	t.Chdir(dir)
	t.Setenv("PATH", dir+";"+os.Getenv("PATH"))
	editor, dest := filepath.Join(dir, "ed.cmd"), filepath.Join(dir, "x&tool&.txt")
	for path, text := range map[string]string{
		editor: "@echo %1>\"%~dp0arg.txt\"\n", dest: "hello", filepath.Join(dir, "tool.cmd"): "@echo ran>\"%~dp0ran.txt\"\n",
	} {
		if err := os.WriteFile(path, []byte(text), 0o755); err != nil {
			t.Fatal(err)
		}
	}
	master := new_control_master(&SSHConnectionData{Binary: filepath.Join(dir, "no-ssh.exe"), Hostname: "test-host"}, "/x", dest)
	started, _ := edit_loop(master, []string{editor})
	if _, serr := os.Stat(filepath.Join(dir, "ran.txt")); serr == nil {
		t.Fatal("the name of the file ran a program")
	}
	if arg, err := os.ReadFile(filepath.Join(dir, "arg.txt")); !started || err != nil || string(arg) != `"`+dest+"\"\r\n" {
		t.Fatalf("the editor got %#v, %v", string(arg), err)
	}
}
