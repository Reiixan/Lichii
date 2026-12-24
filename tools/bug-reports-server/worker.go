package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"os"
	"os/exec"
	"time"
)

const (
	readerTime     = 2 * time.Minute
	maxReaderReply = 32 << 20
	maxAttempts    = 3
)

// readInChild reads a ZIP in a separate process that gets the open file and nothing else: no path, no
// environment and no database. A ZIP that breaks the reader can't break the server.
func readInChild(ctx context.Context, file *os.File) (reading, error) {
	exe, err := os.Executable()
	if err != nil {
		return reading{}, err
	}
	ctx, stop := context.WithTimeout(ctx, readerTime)
	defer stop()
	child := exec.CommandContext(ctx, exe, "read-zip")
	child.Env = []string{"GOMEMLIMIT=192MiB", "GOMAXPROCS=1", "GOTRACEBACK=none"}
	child.Stdin = file
	child.WaitDelay = 5 * time.Second
	out, err := child.StdoutPipe()
	if err != nil {
		return reading{}, err
	}
	if err := child.Start(); err != nil {
		return reading{}, err
	}
	raw, readErr := io.ReadAll(io.LimitReader(out, maxReaderReply+1))
	if len(raw) > maxReaderReply {
		stop()
	}
	if err := child.Wait(); err != nil {
		return reading{}, fmt.Errorf("the reader stopped: %w", err)
	}
	if readErr != nil {
		return reading{}, readErr
	}
	var result reading
	if err := json.Unmarshal(raw, &result); err != nil {
		return reading{}, errors.New("the reader's answer is not valid")
	}
	return result, nil
}

func (s *server) work(ctx context.Context) {
	for ctx.Err() == nil {
		busy, err := s.readNext(ctx)
		if err != nil && ctx.Err() == nil {
			log.Printf("could not read a ZIP: %v", err)
		}
		if busy && err == nil {
			continue
		}
		select {
		case <-ctx.Done():
		case <-s.wake:
		case <-time.After(time.Minute):
		}
	}
}

// readNext reads the oldest waiting ZIP. The attempt is counted first, so a ZIP that takes the whole server
// down is given up on after maxAttempts restarts.
func (s *server) readNext(ctx context.Context) (bool, error) {
	id, attempts, err := s.claim(ctx)
	if errors.Is(err, sql.ErrNoRows) {
		return false, nil
	}
	if err != nil {
		return false, err
	}
	if attempts > maxAttempts {
		return true, s.saveFailure(ctx, id)
	}
	file, err := os.Open(s.zipPath(id))
	if errors.Is(err, os.ErrNotExist) {
		s.mu.Lock()
		defer s.mu.Unlock()
		return true, s.forgetZIP(ctx, id, "missing")
	}
	if err != nil {
		return false, err
	}
	defer file.Close()
	result, err := s.readZIP(ctx, file)
	if ctx.Err() != nil {
		_, err := s.db.ExecContext(context.WithoutCancel(ctx), "UPDATE reports SET read_attempts=read_attempts-1 WHERE id=?", id)
		return false, err
	}
	if err != nil {
		log.Printf("%s: attempt %d: %v", id, attempts, err)
		if attempts == maxAttempts {
			return true, s.saveFailure(ctx, id)
		}
		return true, nil
	}
	if result.Rejected != "" {
		log.Printf("%s: rejected: %s", id, result.Rejected)
	}
	return true, s.saveReading(ctx, id, result)
}

func (s *server) claim(ctx context.Context) (id string, attempts int, err error) {
	s.mu.Lock()
	defer s.mu.Unlock()
	err = s.db.QueryRowContext(ctx, `UPDATE reports SET read_attempts=read_attempts+1 WHERE id=
	    (SELECT id FROM reports WHERE stored AND reading='pending' ORDER BY read_attempts, received_at, id LIMIT 1)
	    RETURNING id, read_attempts`).Scan(&id, &attempts)
	return id, attempts, err
}

func (s *server) saveFailure(ctx context.Context, id string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	_, err := s.db.ExecContext(ctx, `UPDATE reports SET state='rejected', reading='failed', reader_version=?,
	    reject_reason='the ZIP could not be read within the time and memory limits' WHERE id=?`, readerVersion, id)
	return err
}

func (s *server) saveReading(ctx context.Context, id string, result reading) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.write(ctx, func(tx *sql.Tx) error {
		var stored bool
		err := tx.QueryRowContext(ctx, "SELECT stored FROM reports WHERE id=?", id).Scan(&stored)
		if errors.Is(err, sql.ErrNoRows) {
			return nil
		}
		if err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, "DELETE FROM files WHERE report_id=?", id); err != nil {
			return err
		}
		if result.Rejected != "" {
			_, err := tx.ExecContext(ctx, `UPDATE reports SET state='rejected', reading='done', reject_reason=?, reader_version=?
			    WHERE id=?`, result.Rejected, readerVersion, id)
			return err
		}
		if stored {
			insert, err := tx.PrepareContext(ctx, "INSERT INTO files (report_id, path, bytes, packed, deflated, offset, type) VALUES (?,?,?,?,?,?,?)")
			if err != nil {
				return err
			}
			defer insert.Close()
			for _, f := range result.Files {
				if _, err := insert.ExecContext(ctx, id, f.Path, f.Bytes, f.Packed, f.Deflated, f.Offset, f.Type); err != nil {
					return err
				}
			}
		}
		raw, err := json.Marshal(result.Summary)
		if err != nil {
			return err
		}
		if _, err := tx.ExecContext(ctx, `UPDATE reports SET state='received', reading='done', reject_reason='', reader_version=?,
		    summary=? WHERE id=?`, readerVersion, string(raw), id); err != nil {
			return err
		}
		return s.place(ctx, tx, id, result.Summary)
	})
}
