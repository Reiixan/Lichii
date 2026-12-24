package main

import (
	"archive/tar"
	"bytes"
	"io"
	"os"
	"path/filepath"
	"testing"
)

func backup(t *testing.T, dir string, withZIPs bool) []byte {
	t.Helper()
	var out bytes.Buffer
	if err := writeBackup(t.Context(), dir, withZIPs, &out); err != nil {
		t.Fatal(err)
	}
	if left, _ := filepath.Glob(filepath.Join(dir, "backup-*")); len(left) != 0 {
		t.Fatalf("left behind: %v", left)
	}
	return out.Bytes()
}

func TestBackupAndRestore(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	data := bundle(entry{"screenshot.png", pngImage(3, 3)})
	id := s.submit(data, set("state", "stuck"))
	s.api("POST", "/reports/"+id+"/notes", `{"text":"Keep this"}`).want(201, "")
	open := s.sender(randomBytes(1500))
	open.create().want(201, "")
	open.put(0).want(204, "")
	full, small := backup(t, s.dir, true), backup(t, s.dir, false)
	open.put(1).want(204, "")
	open.complete().want(200, "")

	for name, archive := range map[string][]byte{"with ZIPs": full, "without ZIPs": small} {
		t.Run(name, func(t *testing.T) {
			c := testConfig(t.TempDir())
			if err := restoreBackup(t.Context(), c.dir, bytes.NewReader(archive)); err != nil {
				t.Fatal(err)
			}
			if err := restoreBackup(t.Context(), c.dir, bytes.NewReader(archive)); err == nil {
				t.Fatal("restored over existing reports")
			}
			restored := startServer(t, c)
			if got := restored.ids("/reports"); len(got) != 1 || got[0] != id {
				t.Fatalf("reports: %v", got)
			}
			if restored.get("/reports/"+id, "notes", 0, "text") != "Keep this" || restored.get("/reports/"+id, "problem", "title") != "The game froze" {
				t.Fatal("notes or problems are missing")
			}
			zip := restored.api("GET", "/reports/"+id+"/zip", "")
			if name == "without ZIPs" {
				zip.want(404, "not_found")
				if restored.get("/reports/"+id, "zip", "removed") != "missing" {
					t.Fatal("the missing ZIP is not marked")
				}
			} else if zip.want(200, ""); !bytes.Equal(zip.raw, data) {
				t.Fatal("the restored ZIP differs")
			}
		})
	}
}

func rewrite(t *testing.T, archive []byte, change func(*tar.Header, []byte) (*tar.Header, []byte)) []byte {
	t.Helper()
	var out bytes.Buffer
	r, w := tar.NewReader(bytes.NewReader(archive)), tar.NewWriter(&out)
	for {
		header, err := r.Next()
		if err == io.EOF {
			break
		}
		if err != nil {
			t.Fatal(err)
		}
		data, err := io.ReadAll(r)
		if err != nil {
			t.Fatal(err)
		}
		if header, data = change(header, data); header == nil {
			continue
		}
		header.Size = int64(len(data))
		if err := w.WriteHeader(header); err != nil {
			t.Fatal(err)
		}
		if _, err := w.Write(data); err != nil {
			t.Fatal(err)
		}
	}
	if err := w.Close(); err != nil {
		t.Fatal(err)
	}
	return out.Bytes()
}

func TestDamagedBackupsAreRefused(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	id := s.submit(bundle(entry{"frame/data.bin", string(randomBytes(5000))}), nil)
	archive := backup(t, s.dir, true)
	edit := func(name string, change func(*tar.Header, []byte) (*tar.Header, []byte)) []byte {
		return rewrite(t, archive, func(h *tar.Header, data []byte) (*tar.Header, []byte) {
			if h.Name == name {
				return change(h, data)
			}
			return h, data
		})
	}
	drop := func(*tar.Header, []byte) (*tar.Header, []byte) { return nil, nil }
	flip := func(h *tar.Header, data []byte) (*tar.Header, []byte) {
		data[len(data)/2] ^= 0xff
		return h, data
	}
	for name, broken := range map[string][]byte{
		"cut off":     archive[:len(archive)/2],
		"no end":      edit(backupManifest, drop),
		"no database": edit(databaseName, drop),
		"lost ZIP":    edit("zips/"+id+".zip", drop),
		"changed ZIP": edit("zips/"+id+".zip", flip),
		"escaping name": edit("zips/"+id+".zip", func(h *tar.Header, data []byte) (*tar.Header, []byte) {
			h.Name = "zips/../../evil.zip"
			return h, data
		}),
		"empty": nil,
	} {
		t.Run(name, func(t *testing.T) {
			dir := t.TempDir()
			if err := restoreBackup(t.Context(), dir, bytes.NewReader(broken)); err == nil {
				t.Fatal("restored a damaged backup")
			}
			if !gone(filepath.Join(dir, databaseName)) || !gone(filepath.Join(dir, "restore")) {
				t.Fatal("a refused backup left files behind")
			}
		})
	}
}

func TestDataDirectoryIsLocked(t *testing.T) {
	dir := t.TempDir()
	release, err := lockData(dir)
	if err != nil {
		t.Fatal(err)
	}
	if _, err := lockData(dir); err == nil {
		t.Fatal("two servers share a data directory")
	}
	release()
	release, err = lockData(dir)
	if err != nil {
		t.Fatal(err)
	}
	release()
}

func TestStrayFilesAreRemovedAtStart(t *testing.T) {
	c := testConfig(t.TempDir())
	s := startServer(t, c)
	id := s.submit(bundle(), nil)
	s.stop()
	for _, name := range []string{"zips/LR-0000-0000.zip", "backup-1.sqlite3"} {
		if err := os.WriteFile(filepath.Join(c.dir, name), []byte("x"), 0600); err != nil {
			t.Fatal(err)
		}
	}
	s = startServer(t, c)
	if gone(s.zipPath(id)) || !gone(s.zipPath("LR-0000-0000")) || !gone(filepath.Join(c.dir, "backup-1.sqlite3")) {
		t.Fatal("the wrong files were removed at start")
	}
	if err := os.Remove(s.zipPath(id)); err != nil {
		t.Fatal(err)
	}
	s.stop()
	s = startServer(t, c)
	if got := s.get("/reports/"+id, "zip", "removed"); got != "missing" {
		t.Fatalf("a lost ZIP: %v", got)
	}
}
