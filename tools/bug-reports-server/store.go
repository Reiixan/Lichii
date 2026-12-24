package main

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"log"
	"net/http"
	"net/url"
	"os"
	"path/filepath"
	"strings"
	"sync"
	"syscall"
	"time"

	_ "modernc.org/sqlite"
)

const schema = `
CREATE TABLE IF NOT EXISTS problems (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    title TEXT NOT NULL,
    kind TEXT NOT NULL,
    reason TEXT NOT NULL,
    note TEXT NOT NULL DEFAULT '',
    status TEXT NOT NULL DEFAULT 'new',
    status_at INTEGER NOT NULL,
    fixed_in TEXT NOT NULL DEFAULT '',
    reopened_in TEXT NOT NULL DEFAULT '',
    issue TEXT NOT NULL DEFAULT ''
) STRICT;
CREATE TABLE IF NOT EXISTS rules (
    fingerprint TEXT PRIMARY KEY,
    problem_id INTEGER NOT NULL REFERENCES problems(id) ON DELETE CASCADE
) STRICT;
CREATE INDEX IF NOT EXISTS rules_problem ON rules(problem_id);
CREATE TABLE IF NOT EXISTS builds (
    tag TEXT PRIMARY KEY,
    commit_sha TEXT NOT NULL,
    channel TEXT NOT NULL,
    name TEXT NOT NULL DEFAULT '',
    built_at INTEGER,
    first_seen INTEGER NOT NULL
) STRICT;
CREATE TABLE IF NOT EXISTS reports (
    id TEXT PRIMARY KEY,
    key_sha TEXT NOT NULL UNIQUE,
    state TEXT NOT NULL CHECK (state IN ('uploading','received','rejected')),
    kind TEXT NOT NULL,
    created_at INTEGER NOT NULL,
    registered_at INTEGER NOT NULL,
    received_at INTEGER,
    expires_at INTEGER NOT NULL,
    description TEXT NOT NULL,
    build_tag TEXT NOT NULL,
    build_commit TEXT NOT NULL,
    build_channel TEXT NOT NULL,
    os TEXT NOT NULL,
    os_version TEXT NOT NULL,
    arch TEXT NOT NULL,
    program_id TEXT NOT NULL,
    game_version TEXT NOT NULL,
    game_title TEXT NOT NULL,
    switch2 INTEGER NOT NULL,
    gpu_name TEXT NOT NULL,
    gpu_vendor TEXT NOT NULL,
    gpu_driver TEXT NOT NULL,
    gpu_api TEXT NOT NULL,
    game_state TEXT NOT NULL,
    bytes INTEGER NOT NULL,
    sha256 TEXT NOT NULL,
    part_bytes INTEGER NOT NULL,
    stored INTEGER NOT NULL DEFAULT 0,
    removed TEXT NOT NULL DEFAULT '',
    reading TEXT NOT NULL DEFAULT '',
    read_attempts INTEGER NOT NULL DEFAULT 0,
    reader_version INTEGER NOT NULL DEFAULT 0,
    reject_reason TEXT NOT NULL DEFAULT '',
    summary TEXT NOT NULL DEFAULT '{}',
    fingerprint TEXT NOT NULL DEFAULT '',
    matched_by TEXT NOT NULL DEFAULT '',
    matched_line TEXT NOT NULL DEFAULT '',
    problem_id INTEGER REFERENCES problems(id) ON DELETE SET NULL,
    placed_by TEXT NOT NULL DEFAULT '',
    status TEXT NOT NULL DEFAULT 'new',
    issue TEXT NOT NULL DEFAULT '',
    pinned INTEGER NOT NULL DEFAULT 0,
    failed_build TEXT
) STRICT;
CREATE INDEX IF NOT EXISTS reports_registered ON reports(registered_at);
CREATE INDEX IF NOT EXISTS reports_problem ON reports(problem_id);
CREATE TABLE IF NOT EXISTS parts (
    report_id TEXT NOT NULL REFERENCES reports(id) ON DELETE CASCADE,
    n INTEGER NOT NULL,
    bytes INTEGER NOT NULL,
    sha256 TEXT NOT NULL,
    PRIMARY KEY (report_id, n)
) STRICT;
CREATE TABLE IF NOT EXISTS files (
    report_id TEXT NOT NULL REFERENCES reports(id) ON DELETE CASCADE,
    path TEXT NOT NULL,
    bytes INTEGER NOT NULL,
    packed INTEGER NOT NULL,
    deflated INTEGER NOT NULL,
    offset INTEGER NOT NULL,
    type TEXT NOT NULL,
    PRIMARY KEY (report_id, path)
) STRICT;
CREATE TABLE IF NOT EXISTS notes (
    id INTEGER PRIMARY KEY AUTOINCREMENT,
    report_id TEXT NOT NULL REFERENCES reports(id) ON DELETE CASCADE,
    author TEXT NOT NULL,
    text TEXT NOT NULL,
    created_at INTEGER NOT NULL
) STRICT;
CREATE INDEX IF NOT EXISTS notes_report ON notes(report_id);
CREATE TABLE IF NOT EXISTS sends (
    id TEXT PRIMARY KEY,
    problem_id INTEGER NOT NULL,
    day TEXT NOT NULL,
    state TEXT NOT NULL,
    at INTEGER NOT NULL
) STRICT;
CREATE TABLE IF NOT EXISTS daily (
    day TEXT PRIMARY KEY,
    bytes INTEGER NOT NULL
) STRICT;
`

const databaseName = "reports.sqlite3"

type server struct {
	config
	db *sql.DB
	// mu serializes every change to the database and the ZIP directory, so storage accounting, eviction and
	// deletion never race. Bodies are read before it is taken.
	mu      sync.Mutex
	limits  *limiter
	slots   chan struct{}
	active  map[string]int
	slotMu  sync.Mutex
	wake    chan struct{}
	now     func() time.Time
	free    func() (int64, error)
	login   login
	readZIP func(context.Context, *os.File) (reading, error)
}

func openDatabase(path string) (*sql.DB, error) {
	uri := url.URL{Scheme: "file", Path: filepath.ToSlash(path), RawQuery: "_txlock=immediate" +
		"&_pragma=foreign_keys(1)&_pragma=busy_timeout(10000)&_pragma=journal_mode(WAL)&_pragma=synchronous(FULL)" +
		"&_pragma=secure_delete(1)&_pragma=temp_store(MEMORY)"}
	return sql.Open("sqlite", uri.String())
}

func openServer(c config) (*server, error) {
	dir, err := filepath.Abs(c.dir)
	if err != nil {
		return nil, err
	}
	c.dir = dir
	if err := os.MkdirAll(filepath.Join(dir, "zips"), 0700); err != nil {
		return nil, err
	}
	db, err := openDatabase(filepath.Join(dir, databaseName))
	if err != nil {
		return nil, err
	}
	db.SetMaxOpenConns(8)
	s := &server{config: c, db: db, limits: newLimiter(), slots: make(chan struct{}, partSlots),
		active: map[string]int{}, wake: make(chan struct{}, 1), now: time.Now, readZIP: readInChild}
	s.free = func() (int64, error) {
		var fs syscall.Statfs_t
		if err := syscall.Statfs(dir, &fs); err != nil {
			return 0, err
		}
		return int64(fs.Bavail) * int64(fs.Bsize), nil
	}
	if s.login, err = newLogin(c); err != nil {
		db.Close()
		return nil, err
	}
	if _, err := db.Exec(schema); err != nil {
		db.Close()
		return nil, err
	}
	if err := addFailedBuild(db); err != nil {
		db.Close()
		return nil, err
	}
	if err := s.reconcile(context.Background()); err != nil {
		db.Close()
		return nil, err
	}
	return s, nil
}

// addFailedBuild upgrades a database from before reports.failed_build, the build of a failure in the previous session's
// log. It is null when the failure counts for the report's own build, and empty when that log doesn't name one. Stored
// ZIPs are read again and fill it in. Without its ZIP, a report keeps an unknown build.
func addFailedBuild(db *sql.DB) error {
	var known bool
	if err := db.QueryRow("SELECT EXISTS (SELECT 1 FROM pragma_table_info('reports') WHERE name='failed_build')").Scan(&known); err != nil || known {
		return err
	}
	tx, err := db.Begin()
	if err != nil {
		return err
	}
	defer tx.Rollback()
	for _, query := range []string{
		"ALTER TABLE reports ADD COLUMN failed_build TEXT",
		"UPDATE reports SET failed_build='' WHERE matched_line<>'' AND json_extract(summary, '$.log.failure') IS NULL",
	} {
		if _, err := tx.Exec(query); err != nil {
			return err
		}
	}
	return tx.Commit()
}

// lockData keeps two processes from serving or restoring the same data directory.
func lockData(dir string) (func(), error) {
	if err := os.MkdirAll(dir, 0700); err != nil {
		return nil, err
	}
	file, err := os.OpenFile(filepath.Join(dir, "lock"), os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return nil, err
	}
	if err := syscall.Flock(int(file.Fd()), syscall.LOCK_EX|syscall.LOCK_NB); err != nil {
		file.Close()
		return nil, fmt.Errorf("the data directory is in use, stop the running server first: %w", err)
	}
	return func() { file.Close() }, nil
}

func (s *server) zipPath(id string) string { return filepath.Join(s.dir, "zips", id+".zip") }

// reconcile makes the ZIP directory and the database agree after a crash or a restore.
func (s *server) reconcile(ctx context.Context) error {
	stale, _ := filepath.Glob(filepath.Join(s.dir, "backup-*"))
	for _, path := range stale {
		_ = os.Remove(path)
	}
	entries, err := os.ReadDir(filepath.Join(s.dir, "zips"))
	if err != nil {
		return err
	}
	onDisk := map[string]bool{}
	for _, entry := range entries {
		id := strings.TrimSuffix(entry.Name(), ".zip")
		var known bool
		if err := s.db.QueryRowContext(ctx, "SELECT EXISTS (SELECT 1 FROM reports WHERE id=? AND (stored OR state='uploading'))", id).
			Scan(&known); err != nil {
			return err
		}
		if !known {
			if err := os.Remove(filepath.Join(s.dir, "zips", entry.Name())); err != nil {
				return err
			}
			continue
		}
		onDisk[id] = true
	}
	rows, err := s.db.QueryContext(ctx, "SELECT id FROM reports WHERE stored OR state='uploading'")
	if err != nil {
		return err
	}
	var missing []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			rows.Close()
			return err
		}
		if !onDisk[id] {
			missing = append(missing, id)
		}
	}
	if err := rows.Close(); err != nil {
		return err
	}
	for _, id := range missing {
		if err := s.forgetZIP(ctx, id, "missing"); err != nil {
			return err
		}
	}
	_, err = s.db.ExecContext(ctx, `UPDATE reports SET reading='pending', read_attempts=0
	    WHERE stored AND reading IN ('done','failed') AND reader_version<?`, readerVersion)
	return err
}

// forgetZIP drops a ZIP's index and any received parts, then the file. The report's summary stays.
func (s *server) forgetZIP(ctx context.Context, id, reason string) error {
	err := s.write(ctx, func(tx *sql.Tx) error {
		for _, query := range []string{"DELETE FROM files WHERE report_id=?", "DELETE FROM parts WHERE report_id=?"} {
			if _, err := tx.ExecContext(ctx, query, id); err != nil {
				return err
			}
		}
		_, err := tx.ExecContext(ctx, `UPDATE reports SET stored=0, removed=?,
		    reading=CASE reading WHEN 'pending' THEN '' ELSE reading END WHERE id=? AND state<>'uploading'`, reason, id)
		return err
	})
	if err != nil {
		return err
	}
	return s.removeZIP(id)
}

func (s *server) removeZIP(id string) error {
	if err := os.Remove(s.zipPath(id)); err != nil && !errors.Is(err, os.ErrNotExist) {
		return err
	}
	return nil
}

func (s *server) write(ctx context.Context, change func(*sql.Tx) error) error {
	tx, err := s.db.BeginTx(ctx, nil)
	if err != nil {
		return err
	}
	defer tx.Rollback()
	if err := change(tx); err != nil {
		return err
	}
	return tx.Commit()
}

var errStorageFull = &failure{status: 503, code: "storage_full", message: "the report storage is full", retry: time.Hour}

// usage is what the store holds now: finished ZIPs, received parts and the database itself.
type usage struct {
	zips, pinned, parts, promised, database int64
}

func (u usage) total() int64 { return u.zips + u.parts + u.database }

func (s *server) usage(ctx context.Context) (usage, error) {
	var u usage
	err := s.db.QueryRowContext(ctx, `SELECT
	    (SELECT coalesce(sum(bytes),0) FROM reports WHERE stored),
	    (SELECT coalesce(sum(bytes),0) FROM reports WHERE stored AND pinned),
	    (SELECT coalesce(sum(bytes),0) FROM parts),
	    (SELECT coalesce(sum(bytes),0) FROM reports WHERE state='uploading'),
	    (SELECT (page_count-freelist_count)*page_size FROM pragma_page_count, pragma_freelist_count, pragma_page_size)`).
		Scan(&u.zips, &u.pinned, &u.parts, &u.promised, &u.database)
	return u, err
}

// fits reports whether an upload could finish, counting what others were promised. It deletes nothing, so
// uploads that never arrive can't push out reports.
func (s *server) fits(ctx context.Context, size int64) error {
	u, err := s.usage(ctx)
	if err != nil {
		return err
	}
	free, err := s.free()
	if err != nil {
		return err
	}
	if u.pinned+u.database+u.promised+size > s.storeBytes || free-(u.promised-u.parts)-size < s.minFree {
		return errStorageFull
	}
	return nil
}

// makeRoom deletes the oldest unpinned ZIPs until size more bytes fit under the cap. A disk that other
// services filled is not our storage being full, so that case refuses the upload and deletes nothing.
func (s *server) makeRoom(ctx context.Context, size int64) error {
	free, err := s.free()
	if err != nil {
		return err
	}
	if free-size < s.minFree {
		return errStorageFull
	}
	for {
		u, err := s.usage(ctx)
		if err != nil {
			return err
		}
		if u.total()+size <= s.storeBytes {
			return nil
		}
		var oldest string
		err = s.db.QueryRowContext(ctx, `SELECT id FROM reports WHERE stored AND NOT pinned
		    ORDER BY received_at, id LIMIT 1`).Scan(&oldest)
		if errors.Is(err, sql.ErrNoRows) {
			return errStorageFull
		}
		if err != nil {
			return err
		}
		if err := s.forgetZIP(ctx, oldest, "storage"); err != nil {
			return err
		}
		log.Printf("%s: ZIP deleted to make room", oldest)
	}
}

func (s *server) today() string { return s.now().UTC().Format(time.DateOnly) }

func (s *server) budgetLeft(ctx context.Context) (int64, error) {
	var used int64
	err := s.db.QueryRowContext(ctx, "SELECT coalesce((SELECT bytes FROM daily WHERE day=?),0)", s.today()).Scan(&used)
	return s.dailyBytes - used, err
}

func (s *server) overBudget() error {
	next := s.now().UTC().Truncate(24 * time.Hour).Add(24 * time.Hour)
	return &failure{status: 503, code: "not_accepting", message: "today's upload limit is reached", retry: next.Sub(s.now())}
}

func (s *server) spend(ctx context.Context, size int64) error {
	return s.write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "DELETE FROM daily WHERE day<?", s.today()); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, `INSERT INTO daily (day, bytes) VALUES (?,?)
		    ON CONFLICT(day) DO UPDATE SET bytes=bytes+excluded.bytes`, s.today(), size)
		return err
	})
}

// deleteReport removes a report with everything that belongs to it. The caller holds mu.
func (s *server) deleteReport(ctx context.Context, id string) error {
	err := s.write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "DELETE FROM reports WHERE id=?", id); err != nil {
			return err
		}
		return dropEmptyProblems(ctx, tx)
	})
	if err != nil {
		return err
	}
	s.limits.finish(id)
	return s.removeZIP(id)
}

func (s *server) sweep(ctx context.Context) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	rows, err := s.db.QueryContext(ctx, "SELECT id FROM reports WHERE expires_at<=?", s.now().Unix())
	if err != nil {
		return err
	}
	var expired []string
	for rows.Next() {
		var id string
		if err := rows.Scan(&id); err != nil {
			rows.Close()
			return err
		}
		expired = append(expired, id)
	}
	if err := rows.Close(); err != nil {
		return err
	}
	for _, id := range expired {
		if err := s.deleteReport(ctx, id); err != nil {
			return err
		}
		log.Printf("%s: expired", id)
	}
	_, err = s.db.ExecContext(ctx, `DELETE FROM builds WHERE NOT EXISTS (SELECT 1 FROM reports r WHERE builds.tag IN (r.build_tag, r.failed_build))
	    AND NOT EXISTS (SELECT 1 FROM problems p WHERE p.fixed_in=builds.tag)`)
	return err
}

func (s *server) sweepEvery(ctx context.Context, interval time.Duration) {
	for {
		if err := s.sweep(ctx); err != nil && ctx.Err() == nil {
			log.Printf("could not delete expired reports: %v", err)
		}
		select {
		case <-ctx.Done():
			return
		case <-time.After(interval):
		}
	}
}

func (s *server) health(w http.ResponseWriter, r *http.Request) error {
	var one int
	err := s.db.QueryRowContext(r.Context(), "SELECT count(*) FROM (SELECT 1 FROM reports LIMIT 1)").Scan(&one)
	if err == nil {
		_, err = os.Stat(filepath.Join(s.dir, "zips"))
	}
	if err != nil {
		return &failure{status: 503, code: "unavailable", message: "storage is unavailable"}
	}
	reply(w, 200, map[string]string{"status": "ok"})
	return nil
}
