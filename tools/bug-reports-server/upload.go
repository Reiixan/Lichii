package main

import (
	"context"
	"crypto/rand"
	"crypto/sha256"
	"crypto/subtle"
	"database/sql"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"log"
	"net/http"
	"os"
	"path/filepath"
	"regexp"
	"slices"
	"strconv"
	"syscall"
	"time"
	"unicode/utf8"
)

const maxCreateBytes = 64 << 10

var (
	bearerPattern  = regexp.MustCompile(`^Bearer ([A-Za-z0-9_-]{43})$`)
	digestPattern  = regexp.MustCompile(`^[0-9a-f]{64}$`)
	partPattern    = regexp.MustCompile(`^[0-9]{1,4}$`)
	programPattern = regexp.MustCompile(`^[0-9A-F]{16}$`)
)

func (s *server) uploadHandler() http.Handler {
	mux := http.NewServeMux()
	mux.Handle("GET /healthz", endpoint(s.health))
	mux.Handle("GET /v1/status", endpoint(s.status))
	mux.Handle("POST /v1/reports", endpoint(s.create))
	mux.Handle("GET /v1/reports/{id}", endpoint(s.progress))
	mux.Handle("PUT /v1/reports/{id}/parts/{n}", endpoint(drained(s.putPart)))
	mux.Handle("POST /v1/reports/{id}/complete", endpoint(s.complete))
	mux.Handle("DELETE /v1/reports/{id}", endpoint(s.cancel))
	mux.Handle("/", endpoint(notFound))
	return guard("sandbox; default-src 'none'", mux)
}

func timestamp(seconds int64) string { return time.Unix(seconds, 0).UTC().Format(time.RFC3339) }

func (s *server) status(w http.ResponseWriter, r *http.Request) error {
	accepting := !s.paused
	if accepting {
		left, err := s.budgetLeft(r.Context())
		if err != nil {
			return err
		}
		err = s.fits(r.Context(), s.partBytes)
		if err != nil && !errors.As(err, new(*failure)) {
			return err
		}
		accepting = err == nil && left >= s.partBytes
	}
	reply(w, 200, map[string]any{"accepting": accepting, "max_bytes": s.maxBytes, "part_bytes": s.partBytes,
		"message": s.message})
	return nil
}

func reportKey(w http.ResponseWriter, r *http.Request) (string, error) {
	match := bearerPattern.FindStringSubmatch(r.Header.Get("Authorization"))
	if match == nil {
		w.Header().Set("WWW-Authenticate", "Bearer")
		return "", &failure{status: 401, code: "key_required", message: "a report key is required"}
	}
	digest := sha256.Sum256([]byte(match[1]))
	return hex.EncodeToString(digest[:]), nil
}

type upload struct {
	id, state, sha256       string
	bytes, partSize, expiry int64
}

func (u upload) partCount() int64 { return (u.bytes + u.partSize - 1) / u.partSize }

func (u upload) sizeOf(n int64) int64 { return min(u.partSize, u.bytes-n*u.partSize) }

const uploadColumns = "SELECT id, state, sha256, bytes, part_bytes, expires_at, key_sha FROM reports WHERE "

func (s *server) findUpload(ctx context.Context, where, value string) (upload, string, error) {
	var u upload
	var key string
	err := s.db.QueryRowContext(ctx, uploadColumns+where, value).
		Scan(&u.id, &u.state, &u.sha256, &u.bytes, &u.partSize, &u.expiry, &key)
	if errors.Is(err, sql.ErrNoRows) || (err == nil && u.expiry <= s.now().Unix()) {
		return upload{}, "", errNotFound
	}
	return u, key, err
}

// authorize gives the same answer for an unknown, deleted or expired report and for a wrong key.
func (s *server) authorize(ctx context.Context, id, key string) (upload, error) {
	u, stored, err := s.findUpload(ctx, "id=?", id)
	if err != nil {
		return upload{}, err
	}
	if subtle.ConstantTimeCompare([]byte(stored), []byte(key)) != 1 {
		return upload{}, errNotFound
	}
	return u, nil
}

func (s *server) receivedParts(ctx context.Context, id string) ([]int64, error) {
	rows, err := s.db.QueryContext(ctx, "SELECT n FROM parts WHERE report_id=? ORDER BY n", id)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	received := []int64{}
	for rows.Next() {
		var n int64
		if err := rows.Scan(&n); err != nil {
			return nil, err
		}
		received = append(received, n)
	}
	return received, rows.Err()
}

func (s *server) replyProgress(ctx context.Context, w http.ResponseWriter, status int, u upload) error {
	body := map[string]any{"id": u.id, "state": u.state}
	switch u.state {
	case "uploading":
		received, err := s.receivedParts(ctx, u.id)
		if err != nil {
			return err
		}
		body["part_bytes"], body["part_count"], body["received_parts"] = u.partSize, u.partCount(), received
		body["upload_expires_at"] = timestamp(u.expiry)
	case "received":
		body["delete_after"] = timestamp(u.expiry)
	}
	reply(w, status, body)
	return nil
}

func (s *server) progress(w http.ResponseWriter, r *http.Request) error {
	key, err := reportKey(w, r)
	if err != nil {
		return err
	}
	u, err := s.authorize(r.Context(), r.PathValue("id"), key)
	if err != nil {
		return err
	}
	return s.replyProgress(r.Context(), w, 200, u)
}

type createRequest struct {
	Schema      int    `json:"schema"`
	Kind        string `json:"kind"`
	CreatedAt   string `json:"created_at"`
	Description string `json:"description"`
	Build       *struct {
		Tag     string  `json:"tag"`
		Commit  string  `json:"commit"`
		Channel *string `json:"channel"`
	} `json:"build"`
	Platform struct {
		OS      string `json:"os"`
		Version string `json:"os_version"`
		Arch    string `json:"arch"`
	} `json:"platform"`
	Game *struct {
		ProgramID string `json:"program_id"`
		Version   string `json:"version"`
		Title     string `json:"title"`
		Switch2   bool   `json:"switch2"`
	} `json:"game"`
	GPU *struct {
		Name   string `json:"name"`
		Driver string `json:"driver"`
		API    string `json:"api"`
	} `json:"gpu"`
	State *string `json:"state"`
	File  struct {
		Format  string `json:"format"`
		Version int    `json:"format_version"`
		Bytes   int64  `json:"bytes"`
		SHA256  string `json:"sha256"`
	} `json:"file"`
}

func parseCreate(raw []byte) (createRequest, time.Time, error) {
	var c createRequest
	fail := func(message string) (createRequest, time.Time, error) {
		return createRequest{}, time.Time{}, invalid(message)
	}
	if err := json.Unmarshal(raw, &c); err != nil {
		return fail("the body is not a valid report")
	}
	created, err := time.Parse(time.RFC3339, c.CreatedAt)
	switch {
	case c.Schema != 1:
		return fail("schema must be 1")
	case c.Kind != "manual":
		return fail("kind must be manual")
	case err != nil:
		return fail("created_at must be an RFC 3339 time")
	case c.Build == nil:
		return fail("build is required")
	case c.Build.Channel != nil && !slices.Contains([]string{"stable", "nightly", "dev"}, *c.Build.Channel):
		return fail("build.channel is unknown")
	case !slices.Contains([]string{"windows", "linux", "macos", "android"}, c.Platform.OS):
		return fail("platform.os is unknown")
	case c.Platform.Arch == "":
		return fail("platform.arch is required")
	case utf8.RuneCountInString(c.Description) > maxDescription:
		return fail("description is too long")
	case c.Game != nil && !programPattern.MatchString(c.Game.ProgramID):
		return fail("game.program_id must be 16 upper-case hexadecimal digits")
	case c.State != nil && !slices.Contains([]string{"menu", "loading", "running", "paused", "stuck"}, *c.State):
		return fail("state is unknown")
	case c.File.Format != bundleFormat || c.File.Version < 1:
		return fail("file must be a lichii-bug-bundle")
	case c.File.Bytes < 1:
		return fail("file.bytes must be positive")
	case !digestPattern.MatchString(c.File.SHA256):
		return fail("file.sha256 must be a lower-case SHA-256")
	}
	fields := []*string{&c.Build.Tag, &c.Build.Commit, &c.Platform.Version, &c.Platform.Arch}
	if c.Game != nil {
		fields = append(fields, &c.Game.Version, &c.Game.Title)
	}
	if c.GPU != nil {
		fields = append(fields, &c.GPU.Name, &c.GPU.Driver, &c.GPU.API)
	}
	for _, field := range fields {
		if utf8.RuneCountInString(*field) > maxField {
			return fail("a text field is longer than 200 characters")
		}
		*field = cleanLine(*field, maxField)
	}
	c.Description = clean(c.Description, maxDescription)
	return c, created, nil
}

const idAlphabet = "0123456789ABCDEFGHJKMNPQRSTVWXYZ"

func newReportID() string {
	var b [8]byte
	_, _ = rand.Read(b[:])
	for i := range b {
		b[i] = idAlphabet[b[i]&31]
	}
	return "LR-" + string(b[:4]) + "-" + string(b[4:])
}

func orEmpty(s *string) string {
	if s == nil {
		return ""
	}
	return *s
}

func (s *server) create(w http.ResponseWriter, r *http.Request) error {
	key, err := reportKey(w, r)
	if err != nil {
		return err
	}
	raw, err := io.ReadAll(io.LimitReader(r.Body, maxCreateBytes+1))
	if err != nil {
		return errBodyLost
	}
	if len(raw) > maxCreateBytes {
		return invalid("the request is larger than 64 KiB")
	}
	c, created, err := parseCreate(raw)
	if err != nil {
		return err
	}
	ctx := context.WithoutCancel(r.Context())
	s.mu.Lock()
	defer s.mu.Unlock()
	u, _, err := s.findUpload(ctx, "key_sha=?", key)
	if err == nil {
		if u.bytes != c.File.Bytes || u.sha256 != c.File.SHA256 {
			return &failure{status: 409, code: "key_reused", message: "this key belongs to another file"}
		}
		return s.replyProgress(ctx, w, 200, u)
	}
	if err != errNotFound {
		return err
	}
	var expired string
	if s.db.QueryRowContext(ctx, "SELECT id FROM reports WHERE key_sha=?", key).Scan(&expired) == nil {
		if err := s.deleteReport(ctx, expired); err != nil {
			return err
		}
	}
	if s.paused {
		return &failure{status: 503, code: "not_accepting", message: "reports are paused", retry: time.Hour}
	}
	if c.File.Bytes > s.maxBytes {
		return &failure{status: 413, code: "too_large", message: "the ZIP is too large", extra: map[string]any{"max_bytes": s.maxBytes}}
	}
	now := s.now()
	sender := s.limits.sender(r)
	if err := s.limits.check(sender, now); err != nil {
		return err
	}
	var unfinished int
	if err := s.db.QueryRowContext(ctx, "SELECT count(*) FROM reports WHERE state='uploading' AND expires_at>?", now.Unix()).
		Scan(&unfinished); err != nil {
		return err
	}
	var silent string
	if unfinished >= maxUnfinished {
		// An upload expires uploadExpiry after its last part, so the first to expire has been silent the longest.
		err := s.db.QueryRowContext(ctx, `SELECT id FROM reports WHERE state='uploading' AND expires_at>? AND expires_at<?
		    ORDER BY expires_at, id LIMIT 1`, now.Unix(), now.Add(uploadExpiry-silentUpload).Unix()).Scan(&silent)
		if errors.Is(err, sql.ErrNoRows) {
			return &failure{status: 503, code: "not_accepting", message: "too many uploads are in progress", retry: 10 * time.Minute}
		}
		if err != nil {
			return err
		}
	}
	left, err := s.budgetLeft(ctx)
	if err != nil {
		return err
	}
	if left < c.File.Bytes {
		return s.overBudget()
	}
	if err := s.fits(ctx, c.File.Bytes); err != nil {
		return err
	}
	if silent != "" {
		if err := s.deleteReport(ctx, silent); err != nil {
			return err
		}
		log.Printf("%s: unfinished upload dropped to make place", silent)
	}
	u = upload{id: newReportID(), state: "uploading", sha256: c.File.SHA256, bytes: c.File.Bytes, partSize: s.partBytes,
		expiry: now.Add(uploadExpiry).Unix()}
	var program, gameVersion, title, gpu, driver, api string
	switch2 := false
	if c.Game != nil {
		program, gameVersion, title, switch2 = c.Game.ProgramID, c.Game.Version, c.Game.Title, c.Game.Switch2
	}
	if c.GPU != nil {
		gpu, driver, api = c.GPU.Name, c.GPU.Driver, c.GPU.API
	}
	err = s.write(ctx, func(tx *sql.Tx) error {
		_, err := tx.ExecContext(ctx, `INSERT INTO reports (id, key_sha, state, kind, created_at, registered_at, expires_at,
		    description, build_tag, build_commit, build_channel, os, os_version, arch, program_id, game_version, game_title,
		    switch2, gpu_name, gpu_vendor, gpu_driver, gpu_api, game_state, bytes, sha256, part_bytes)
		    VALUES (?,?,'uploading',?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?,?)`, u.id, key, c.Kind, created.Unix(), now.Unix(),
			u.expiry, c.Description, c.Build.Tag, c.Build.Commit, orEmpty(c.Build.Channel), c.Platform.OS, c.Platform.Version,
			c.Platform.Arch, program, gameVersion, title, switch2, gpu, gpuVendor(gpu), driver, api,
			orEmpty(c.State), u.bytes, u.sha256, u.partSize)
		if err != nil || c.Build.Tag == "" {
			return err
		}
		_, err = tx.ExecContext(ctx, "INSERT INTO builds (tag, commit_sha, channel, first_seen) VALUES (?,?,?,?) ON CONFLICT DO NOTHING",
			c.Build.Tag, c.Build.Commit, orEmpty(c.Build.Channel), now.Unix())
		return err
	})
	if err != nil {
		return err
	}
	s.limits.add(sender, u.id, now)
	return s.replyProgress(ctx, w, 201, u)
}

var (
	errBodyLost     = &failure{status: 408, code: "request_timeout", message: "the body did not arrive"}
	errPartMismatch = &failure{status: 422, code: "part_mismatch", message: "wrong part size or hash"}
	errComplete     = &failure{status: 409, code: "already_complete", message: "the report is complete"}
)

// drained reads the rest of a refused part, so a client that sends its whole body first still gets the answer
// instead of a reset connection. It skips clients that wait for 100 Continue, because they send nothing yet.
func drained(handle endpoint) endpoint {
	return func(w http.ResponseWriter, r *http.Request) error {
		err := handle(w, r)
		if err != nil && r.Header.Get("Expect") == "" {
			_, _ = io.CopyN(io.Discard, newStallReader(w, r), partBytes)
		}
		return err
	}
}

func (s *server) takeSlot(id string) (func(), error) {
	s.slotMu.Lock()
	defer s.slotMu.Unlock()
	busy := &failure{status: 429, code: "rate_limited", message: "too many parts at once", retry: 5 * time.Second}
	if s.active[id] >= partsPerReport {
		return nil, busy
	}
	select {
	case s.slots <- struct{}{}:
	default:
		return nil, busy
	}
	s.active[id]++
	return func() {
		s.slotMu.Lock()
		defer s.slotMu.Unlock()
		if s.active[id]--; s.active[id] == 0 {
			delete(s.active, id)
		}
		<-s.slots
	}, nil
}

func (s *server) putPart(w http.ResponseWriter, r *http.Request) error {
	key, err := reportKey(w, r)
	if err != nil {
		return err
	}
	u, err := s.authorize(r.Context(), r.PathValue("id"), key)
	if err != nil {
		return err
	}
	if u.state != "uploading" {
		return errComplete
	}
	if !partPattern.MatchString(r.PathValue("n")) {
		return invalid("no such part")
	}
	n, _ := strconv.ParseInt(r.PathValue("n"), 10, 64)
	if n >= u.partCount() {
		return invalid("no such part")
	}
	size, digest := u.sizeOf(n), r.Header.Get("X-Part-SHA256")
	if !digestPattern.MatchString(digest) || (r.ContentLength >= 0 && r.ContentLength != size) {
		return errPartMismatch
	}
	release, err := s.takeSlot(u.id)
	if err != nil {
		return err
	}
	defer release()
	// Cloudflare may drop Content-Length, so the size is counted here. The spare byte shows a body that is too long.
	data := make([]byte, size+1)
	got, err := io.ReadFull(newStallReader(w, r), data)
	if err == nil {
		return errPartMismatch
	}
	if !errors.Is(err, io.ErrUnexpectedEOF) && !errors.Is(err, io.EOF) {
		return errBodyLost
	}
	data = data[:got]
	sum := sha256.Sum256(data)
	if int64(got) != size || hex.EncodeToString(sum[:]) != digest {
		return errPartMismatch
	}
	if err := s.savePart(context.WithoutCancel(r.Context()), u.id, key, n, data, digest); err != nil {
		return err
	}
	w.WriteHeader(204)
	return nil
}

func (s *server) savePart(ctx context.Context, id, key string, n int64, data []byte, digest string) error {
	s.mu.Lock()
	defer s.mu.Unlock()
	u, err := s.authorize(ctx, id, key)
	if err != nil {
		return err
	}
	if u.state != "uploading" {
		return errComplete
	}
	expiry := s.now().Add(uploadExpiry).Unix()
	var have string
	err = s.db.QueryRowContext(ctx, "SELECT sha256 FROM parts WHERE report_id=? AND n=?", id, n).Scan(&have)
	if err != nil && !errors.Is(err, sql.ErrNoRows) {
		return err
	}
	if have == digest {
		_, err := s.db.ExecContext(ctx, "UPDATE reports SET expires_at=? WHERE id=?", expiry, id)
		return err
	}
	size := int64(len(data))
	left, err := s.budgetLeft(ctx)
	if err != nil {
		return err
	}
	if left < size {
		return s.overBudget()
	}
	// The old copy stops counting before its bytes are overwritten, so a crash here can't leave a torn part marked good.
	if have != "" {
		if _, err := s.db.ExecContext(ctx, "DELETE FROM parts WHERE report_id=? AND n=?", id, n); err != nil {
			return err
		}
	}
	if err := s.makeRoom(ctx, size); err != nil {
		return err
	}
	if err := s.spend(ctx, size); err != nil {
		return err
	}
	if err := s.writePart(id, data, n*u.partSize); err != nil {
		if errors.Is(err, syscall.ENOSPC) || errors.Is(err, syscall.EDQUOT) {
			return errStorageFull
		}
		return err
	}
	return s.write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "INSERT INTO parts (report_id, n, bytes, sha256) VALUES (?,?,?,?)", id, n, size, digest); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, "UPDATE reports SET expires_at=? WHERE id=?", expiry, id)
		return err
	})
}

func (s *server) writePart(id string, data []byte, offset int64) error {
	path := s.zipPath(id)
	_, err := os.Lstat(path)
	created := errors.Is(err, os.ErrNotExist)
	file, err := os.OpenFile(path, os.O_CREATE|os.O_RDWR, 0600)
	if err != nil {
		return err
	}
	defer file.Close()
	if _, err := file.WriteAt(data, offset); err != nil {
		return err
	}
	if err := file.Sync(); err != nil {
		return err
	}
	if created {
		return syncDir(filepath.Dir(path))
	}
	return nil
}

func syncDir(path string) error {
	dir, err := os.Open(path)
	if err != nil {
		return err
	}
	defer dir.Close()
	return dir.Sync()
}

func fileDigest(path string) (string, int64, error) {
	file, err := os.Open(path)
	if err != nil {
		return "", 0, err
	}
	defer file.Close()
	hash := sha256.New()
	size, err := io.Copy(hash, file)
	return hex.EncodeToString(hash.Sum(nil)), size, err
}

func (s *server) complete(w http.ResponseWriter, r *http.Request) error {
	key, err := reportKey(w, r)
	if err != nil {
		return err
	}
	ctx := context.WithoutCancel(r.Context())
	s.mu.Lock()
	defer s.mu.Unlock()
	u, err := s.authorize(ctx, r.PathValue("id"), key)
	if err != nil {
		return err
	}
	if u.state != "uploading" {
		return s.replyProgress(ctx, w, 200, u)
	}
	received, err := s.receivedParts(ctx, u.id)
	if err != nil {
		return err
	}
	if missing := missingParts(received, u.partCount()); len(missing) != 0 {
		return &failure{status: 409, code: "parts_missing", message: fmt.Sprintf("%d parts are missing", len(missing)),
			extra: map[string]any{"missing_parts": missing}}
	}
	digest, size, err := fileDigest(s.zipPath(u.id))
	if err != nil {
		return err
	}
	if digest != u.sha256 || size != u.bytes {
		if err := s.forgetZIP(ctx, u.id, ""); err != nil {
			return err
		}
		return &failure{status: 422, code: "file_mismatch", message: "the joined file has the wrong hash"}
	}
	now := s.now()
	u.state, u.expiry = "received", now.Add(s.retention).Unix()
	err = s.write(ctx, func(tx *sql.Tx) error {
		if _, err := tx.ExecContext(ctx, "DELETE FROM parts WHERE report_id=?", u.id); err != nil {
			return err
		}
		_, err := tx.ExecContext(ctx, `UPDATE reports SET state='received', stored=1, reading='pending', received_at=?, expires_at=?
		    WHERE id=?`, now.Unix(), u.expiry, u.id)
		return err
	})
	if err != nil {
		return err
	}
	s.limits.finish(u.id)
	select {
	case s.wake <- struct{}{}:
	default:
	}
	log.Printf("%s: received %d bytes", u.id, u.bytes)
	return s.replyProgress(ctx, w, 200, u)
}

func missingParts(received []int64, count int64) []int64 {
	var missing []int64
	for n := range count {
		if _, found := slices.BinarySearch(received, n); !found {
			missing = append(missing, n)
		}
	}
	return missing
}

func (s *server) cancel(w http.ResponseWriter, r *http.Request) error {
	key, err := reportKey(w, r)
	if err != nil {
		return err
	}
	ctx := context.WithoutCancel(r.Context())
	s.mu.Lock()
	defer s.mu.Unlock()
	u, err := s.authorize(ctx, r.PathValue("id"), key)
	if err != nil {
		return err
	}
	if err := s.deleteReport(ctx, u.id); err != nil {
		return err
	}
	w.WriteHeader(204)
	return nil
}
