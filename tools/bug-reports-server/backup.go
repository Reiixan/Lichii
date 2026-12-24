package main

import (
	"archive/tar"
	"bufio"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strings"
	"time"
)

const backupManifest = "complete.json"

type manifest struct {
	Version int `json:"version"`
	ZIPs    int `json:"zips"`
}

// writeBackup works while the server runs. The database is copied first and finished ZIPs never change, so the
// archive is consistent. The manifest comes last, so a cut-off archive is refused on restore.
func writeBackup(ctx context.Context, dir string, withZIPs bool, dst io.Writer) error {
	if _, err := os.Stat(filepath.Join(dir, databaseName)); err != nil {
		return err
	}
	live, err := openDatabase(filepath.Join(dir, databaseName))
	if err != nil {
		return err
	}
	defer live.Close()
	copyPath := filepath.Join(dir, fmt.Sprintf("backup-%d.sqlite3", os.Getpid()))
	defer func() {
		for _, suffix := range []string{"", "-wal", "-shm", "-journal"} {
			_ = os.Remove(copyPath + suffix)
		}
	}()
	if _, err := live.ExecContext(ctx, "VACUUM INTO ?", copyPath); err != nil {
		return err
	}
	ids, err := prepareCopy(ctx, copyPath)
	if err != nil {
		return err
	}
	archive := tar.NewWriter(dst)
	if err := addFile(archive, databaseName, copyPath); err != nil {
		return err
	}
	done := manifest{Version: 1}
	if withZIPs {
		for _, id := range ids {
			err := addFile(archive, "zips/"+id+".zip", filepath.Join(dir, "zips", id+".zip"))
			if errors.Is(err, os.ErrNotExist) {
				continue
			}
			if err != nil {
				return err
			}
			done.ZIPs++
		}
	}
	raw, err := json.Marshal(done)
	if err != nil {
		return err
	}
	if err := archive.WriteHeader(&tar.Header{Name: backupManifest, Mode: 0600, Size: int64(len(raw)), ModTime: time.Now()}); err != nil {
		return err
	}
	if _, err := archive.Write(raw); err != nil {
		return err
	}
	return archive.Close()
}

// prepareCopy removes unfinished uploads from the copied database and returns the reports that have a ZIP.
func prepareCopy(ctx context.Context, path string) ([]string, error) {
	db, err := openDatabase(path)
	if err != nil {
		return nil, err
	}
	defer db.Close()
	db.SetMaxOpenConns(1)
	for _, query := range []string{"PRAGMA journal_mode=DELETE", "DELETE FROM reports WHERE state='uploading'"} {
		if _, err := db.ExecContext(ctx, query); err != nil {
			return nil, err
		}
	}
	rows, err := db.QueryContext(ctx, "SELECT id FROM reports WHERE stored ORDER BY id")
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var ids []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			return nil, err
		}
		ids = append(ids, id)
	}
	return ids, rows.Err()
}

func addFile(archive *tar.Writer, name, path string) error {
	file, err := os.Open(path)
	if err != nil {
		return err
	}
	defer file.Close()
	info, err := file.Stat()
	if err != nil {
		return err
	}
	if err := archive.WriteHeader(&tar.Header{Name: name, Mode: 0600, Size: info.Size(), ModTime: info.ModTime()}); err != nil {
		return err
	}
	_, err = io.Copy(archive, file)
	return err
}

var backupZIP = regexp.MustCompile(`^zips/(LR-[0-9A-Z]{4}-[0-9A-Z]{4})\.zip$`)

// restoreBackup unpacks beside the data, checks everything, and only then moves it into an empty data directory.
func restoreBackup(ctx context.Context, dir string, src io.Reader) error {
	if _, err := os.Stat(filepath.Join(dir, databaseName)); !errors.Is(err, os.ErrNotExist) {
		return errors.New("the data directory already holds reports, restore into an empty one")
	}
	staging := filepath.Join(dir, "restore")
	if err := os.RemoveAll(staging); err != nil {
		return err
	}
	defer os.RemoveAll(staging)
	if err := os.MkdirAll(filepath.Join(staging, "zips"), 0700); err != nil {
		return err
	}
	found, done, err := unpackBackup(staging, src)
	if err != nil {
		return err
	}
	if done.Version != 1 || done.ZIPs != len(found) {
		return errors.New("the backup is incomplete")
	}
	if err := checkRestored(ctx, staging, found); err != nil {
		return err
	}
	if err := os.MkdirAll(filepath.Join(dir, "zips"), 0700); err != nil {
		return err
	}
	for id := range found {
		if err := os.Rename(filepath.Join(staging, "zips", id+".zip"), filepath.Join(dir, "zips", id+".zip")); err != nil {
			return err
		}
	}
	if err := syncDir(filepath.Join(dir, "zips")); err != nil {
		return err
	}
	if err := os.Rename(filepath.Join(staging, databaseName), filepath.Join(dir, databaseName)); err != nil {
		return err
	}
	return syncDir(dir)
}

func unpackBackup(staging string, src io.Reader) (map[string]bool, manifest, error) {
	found := map[string]bool{}
	var done manifest
	archive := tar.NewReader(bufio.NewReader(src))
	for {
		header, err := archive.Next()
		if errors.Is(err, io.EOF) {
			return found, done, nil
		}
		if err != nil {
			return nil, done, fmt.Errorf("the backup is damaged: %w", err)
		}
		zip := backupZIP.FindStringSubmatch(header.Name)
		switch {
		case header.Typeflag != tar.TypeReg || done.Version != 0:
			return nil, done, errors.New("the backup has an unexpected entry")
		case header.Name == backupManifest:
			if err := json.NewDecoder(io.LimitReader(archive, 4096)).Decode(&done); err != nil {
				return nil, done, err
			}
			continue
		case zip != nil:
			found[zip[1]] = true
		case header.Name != databaseName:
			return nil, done, errors.New("the backup has an unexpected entry")
		}
		file, err := os.OpenFile(filepath.Join(staging, filepath.FromSlash(header.Name)), os.O_CREATE|os.O_EXCL|os.O_WRONLY, 0600)
		if err != nil {
			return nil, done, err
		}
		_, err = io.Copy(file, archive)
		if err := errors.Join(err, file.Sync(), file.Close()); err != nil {
			return nil, done, err
		}
	}
}

func checkRestored(ctx context.Context, staging string, found map[string]bool) error {
	path := filepath.Join(staging, databaseName)
	if _, err := os.Stat(path); err != nil {
		return errors.New("the backup has no database")
	}
	db, err := openDatabase(path)
	if err != nil {
		return err
	}
	defer db.Close()
	db.SetMaxOpenConns(1)
	var verdict string
	if err := db.QueryRowContext(ctx, "PRAGMA integrity_check").Scan(&verdict); err != nil || verdict != "ok" {
		return errors.Join(errors.New("the backup's database is damaged"), err)
	}
	for id := range found {
		var want string
		if err := db.QueryRowContext(ctx, "SELECT sha256 FROM reports WHERE id=? AND stored", id).Scan(&want); err != nil {
			return fmt.Errorf("%s is not in the backup's database: %w", id, err)
		}
		got, _, err := fileDigest(filepath.Join(staging, "zips", id+".zip"))
		if err != nil {
			return err
		}
		if got != want {
			return fmt.Errorf("%s.zip is damaged in the backup", id)
		}
	}
	// Without a write-ahead log the database is one file, so it can be moved.
	if _, err := db.ExecContext(ctx, "PRAGMA journal_mode=DELETE"); err != nil {
		return err
	}
	if leftovers, _ := filepath.Glob(path + "-*"); len(leftovers) != 0 {
		return errors.New("could not close the restored database: " + strings.Join(leftovers, " "))
	}
	return nil
}
