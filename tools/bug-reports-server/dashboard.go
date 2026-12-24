package main

import (
	"bufio"
	"cmp"
	"compress/flate"
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"io"
	"log"
	"math"
	"mime"
	"net/http"
	"net/url"
	"os"
	"path"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
	_ "time/tzdata"
)

const (
	apiPrefix      = "/api/v1"
	apiPolicy      = "sandbox; default-src 'none'"
	maxEditBytes   = 64 << 10
	maxNote        = 10000
	maxTitle       = 200
	maxProblemNote = 2000
	quietAfter     = 5
	uploadStopped  = 10 * time.Minute
	maxPage        = 200
	maxMoved       = 500
	downloadLimit  = time.Hour
	screenshotPath = "screenshot.png"
)

var (
	statuses        = []string{"new", "investigating", "fixed", "ignored"}
	buildTagPattern = regexp.MustCompile(`^[A-Za-z0-9][A-Za-z0-9._-]{0,99}$`)
	issuePattern    = regexp.MustCompile(`^https://github\.com/[A-Za-z0-9-]{1,39}/[A-Za-z0-9._-]{1,100}/(issues|pull)/[1-9][0-9]{0,9}$`)
)

type personKey struct{}

func (s *server) dashboardHandler() http.Handler {
	mux := http.NewServeMux()
	route := func(pattern string, handle endpoint) {
		method, rest, _ := strings.Cut(pattern, " ")
		mux.Handle(method+" "+apiPrefix+rest, handle)
	}
	route("GET /me", func(w http.ResponseWriter, r *http.Request) error {
		reply(w, 200, map[string]any{"name": person(r)})
		return nil
	})
	route("GET /server", s.serverInfo)
	route("GET /overview", s.overview)
	route("GET /games", s.listGames)
	route("GET /builds", s.listBuilds)
	route("GET /reports", s.listReports)
	route("GET /reports/{id}", s.getReport)
	route("PATCH /reports/{id}", s.editReport)
	route("DELETE /reports/{id}", s.removeReport)
	route("POST /reports/{id}/notes", s.addNote)
	route("DELETE /reports/{id}/notes/{note}", s.removeNote)
	route("GET /reports/{id}/log", s.readReportLog)
	route("GET /reports/{id}/files", s.listFiles)
	route("GET /reports/{id}/files/{path...}", s.serveFile)
	route("GET /reports/{id}/zip", s.serveZIP)
	route("GET /problems", s.listProblems)
	route("POST /problems", s.groupReports)
	route("GET /problems/{id}", s.getProblem)
	route("PATCH /problems/{id}", s.editProblem)
	route("POST /problems/{id}/merge", s.mergeProblem)
	route("GET /problems/{id}/brief", s.getBrief)
	route("POST /problems/{id}/send", s.sendToCapy)
	mux.Handle(apiPrefix+"/", endpoint(notFound))
	mux.Handle("/", pages())
	// The login is a cookie at Cloudflare's edge, so another site could send requests with it. Those are refused.
	protected := http.NewCrossOriginProtection().Handler(mux)
	return guard(apiPolicy, endpoint(func(w http.ResponseWriter, r *http.Request) error {
		if r.Method == http.MethodGet && r.URL.Path == "/healthz" {
			return s.health(w, r)
		}
		name, err := s.login.person(r)
		if err != nil {
			return err
		}
		protected.ServeHTTP(w, r.WithContext(context.WithValue(r.Context(), personKey{}, name)))
		return nil
	}))
}

func person(r *http.Request) string {
	name, _ := r.Context().Value(personKey{}).(string)
	return name
}

func params(r *http.Request, allowed ...string) (url.Values, error) {
	q, err := url.ParseQuery(r.URL.RawQuery)
	if err != nil {
		return nil, invalid("invalid query string")
	}
	for name, values := range q {
		if len(values) != 1 || !slices.Contains(allowed, name) {
			return nil, invalid("unknown or repeated query parameter")
		}
	}
	return q, nil
}

func bounds(q url.Values) (limit, offset int, err error) {
	limit = 50
	if q.Has("limit") {
		if limit, err = strconv.Atoi(q.Get("limit")); err != nil || limit < 1 || limit > maxPage {
			return 0, 0, invalid("limit must be 1..200")
		}
	}
	if q.Has("offset") {
		if offset, err = strconv.Atoi(q.Get("offset")); err != nil || offset < 0 || offset > 10_000_000 {
			return 0, 0, invalid("offset must be 0..10000000")
		}
	}
	return limit, offset, nil
}

func replyPage[T any](w http.ResponseWriter, name string, items []T, limit, offset int) {
	var next *int
	if len(items) > limit {
		items = items[:limit]
		end := offset + limit
		next = &end
	}
	reply(w, 200, map[string]any{name: items, "next_offset": next})
}

func readEdit(r *http.Request, value any) error {
	kind, _, _ := mime.ParseMediaType(r.Header.Get("Content-Type"))
	if kind != "application/json" {
		return &failure{status: 415, code: "unsupported_media_type", message: "expected application/json"}
	}
	raw, err := io.ReadAll(io.LimitReader(r.Body, maxEditBytes+1))
	if err != nil || len(raw) > maxEditBytes {
		return invalid("the body is missing or too large")
	}
	decoder := json.NewDecoder(strings.NewReader(string(raw)))
	decoder.DisallowUnknownFields()
	if err := decoder.Decode(value); err != nil || decoder.More() {
		return invalid("the body does not match this request")
	}
	return nil
}

func pathNumber(r *http.Request, name string) (int64, error) {
	n, err := strconv.ParseInt(r.PathValue(name), 10, 64)
	if err != nil || n < 1 {
		return 0, errNotFound
	}
	return n, nil
}

func (s *server) serverInfo(w http.ResponseWriter, r *http.Request) error {
	u, err := s.usage(r.Context())
	if err != nil {
		return err
	}
	free, err := s.free()
	if err != nil {
		return err
	}
	left, err := s.budgetLeft(r.Context())
	if err != nil {
		return err
	}
	var uploading, waiting int
	if err := s.db.QueryRowContext(r.Context(), `SELECT count(*) FILTER (WHERE state='uploading'),
	    count(*) FILTER (WHERE stored AND reading='pending') FROM reports`).Scan(&uploading, &waiting); err != nil {
		return err
	}
	reply(w, 200, map[string]any{
		"paused": s.paused,
		"storage": map[string]any{"used": u.total(), "limit": s.storeBytes, "pinned": u.pinned, "disk_free": free,
			"disk_reserve": s.minFree},
		"today":           map[string]any{"left": max(0, left), "limit": s.dailyBytes},
		"uploads":         map[string]any{"unfinished": uploading, "limit": maxUnfinished},
		"waiting_to_read": waiting,
		"max_bytes":       s.maxBytes,
		"retention_days":  int(s.retention.Hours() / 24),
	})
	return nil
}

func (s *server) listGames(w http.ResponseWriter, r *http.Request) error {
	rows, err := s.db.QueryContext(r.Context(), `SELECT program_id, max(game_title), count(*) FROM reports
	    GROUP BY program_id ORDER BY count(*) DESC, program_id LIMIT 1000`)
	if err != nil {
		return err
	}
	defer rows.Close()
	type game struct {
		ProgramID string `json:"program_id"`
		Title     string `json:"title"`
		Reports   int    `json:"reports"`
	}
	games := []game{}
	for rows.Next() {
		var g game
		if err := rows.Scan(&g.ProgramID, &g.Title, &g.Reports); err != nil {
			return err
		}
		games = append(games, g)
	}
	if err := rows.Err(); err != nil {
		return err
	}
	reply(w, 200, map[string]any{"games": games})
	return nil
}

type buildInfo struct {
	Tag     string `json:"tag"`
	Commit  string `json:"commit"`
	Channel string `json:"channel"`
}

type platformInfo struct {
	OS      string `json:"os"`
	Version string `json:"os_version"`
	Arch    string `json:"arch"`
}

type gameInfo struct {
	ProgramID string `json:"program_id"`
	Version   string `json:"version"`
	Title     string `json:"title"`
	Switch2   bool   `json:"switch2"`
}

type gpuInfo struct {
	Name   string `json:"name"`
	Vendor string `json:"vendor"`
	Driver string `json:"driver"`
	API    string `json:"api"`
}

// uploadInfo is there while a report's ZIP has not arrived.
type uploadInfo struct {
	Received   int64  `json:"received_bytes"`
	LastPartAt string `json:"last_part_at"`
	Stopped    bool   `json:"stopped"`
}

type zipInfo struct {
	Bytes        int64  `json:"bytes"`
	SHA256       string `json:"sha256"`
	Stored       bool   `json:"stored"`
	Removed      string `json:"removed"`
	Reading      string `json:"reading"`
	RejectReason string `json:"reject_reason"`
}

type reportItem struct {
	ID            string       `json:"id"`
	State         string       `json:"state"`
	Kind          string       `json:"kind"`
	CreatedAt     string       `json:"created_at"`
	StartedAt     string       `json:"upload_started_at"`
	ReceivedAt    *string      `json:"received_at"`
	ExpiresAt     string       `json:"expires_at"`
	Description   string       `json:"description"`
	Build         buildInfo    `json:"build"`
	Platform      platformInfo `json:"platform"`
	Game          *gameInfo    `json:"game"`
	GPU           *gpuInfo     `json:"gpu"`
	GameState     string       `json:"game_state"`
	ZIP           zipInfo      `json:"zip"`
	Upload        *uploadInfo  `json:"upload"`
	ProblemID     *int64       `json:"problem_id"`
	MatchedBy     string       `json:"matched_by"`
	MatchedLine   string       `json:"matched_line"`
	Status        string       `json:"status"`
	Issue         string       `json:"issue"`
	Pinned        bool         `json:"pinned"`
	NoteCount     int          `json:"note_count"`
	HasScreenshot bool         `json:"has_screenshot"`
}

const reportColumns = `SELECT r.id, r.state, r.kind, r.created_at, r.registered_at, r.received_at, r.expires_at, r.description,
    r.build_tag, r.build_commit, r.build_channel, r.os, r.os_version, r.arch, r.program_id, r.game_version, r.game_title,
    r.switch2, r.gpu_name, r.gpu_vendor, r.gpu_driver, r.gpu_api, r.game_state, r.bytes, r.sha256, r.stored, r.removed, r.reading,
    r.reject_reason, r.problem_id, r.matched_by, r.matched_line, r.status, r.issue, r.pinned,
    (SELECT count(*) FROM notes n WHERE n.report_id=r.id), (SELECT coalesce(sum(p.bytes),0) FROM parts p WHERE p.report_id=r.id),
    ` + hasScreenshot

const hasScreenshot = "EXISTS (SELECT 1 FROM files f WHERE f.report_id=r.id AND f.path='" + screenshotPath + "' AND f.type LIKE 'image/%')"

func (s *server) scanReport(row interface{ Scan(...any) error }, more ...any) (reportItem, error) {
	var item reportItem
	var game gameInfo
	var gpu gpuInfo
	var created, started, expires, arrived int64
	var received sql.NullInt64
	err := row.Scan(append([]any{&item.ID, &item.State, &item.Kind, &created, &started, &received, &expires, &item.Description,
		&item.Build.Tag, &item.Build.Commit, &item.Build.Channel, &item.Platform.OS, &item.Platform.Version, &item.Platform.Arch,
		&game.ProgramID, &game.Version, &game.Title, &game.Switch2, &gpu.Name, &gpu.Vendor, &gpu.Driver, &gpu.API, &item.GameState,
		&item.ZIP.Bytes, &item.ZIP.SHA256, &item.ZIP.Stored, &item.ZIP.Removed, &item.ZIP.Reading, &item.ZIP.RejectReason,
		&item.ProblemID, &item.MatchedBy, &item.MatchedLine, &item.Status, &item.Issue, &item.Pinned, &item.NoteCount, &arrived,
		&item.HasScreenshot}, more...)...)
	if errors.Is(err, sql.ErrNoRows) {
		return item, errNotFound
	}
	if err != nil {
		return item, err
	}
	item.CreatedAt, item.StartedAt, item.ExpiresAt = timestamp(created), timestamp(started), timestamp(expires)
	if received.Valid {
		at := timestamp(received.Int64)
		item.ReceivedAt = &at
	}
	if item.State == "uploading" {
		last := time.Unix(expires, 0).Add(-uploadExpiry)
		item.Upload = &uploadInfo{arrived, timestamp(last.Unix()), s.now().Sub(last) > uploadStopped}
	}
	if game.ProgramID != "" {
		item.Game = &game
	}
	if gpu != (gpuInfo{}) {
		item.GPU = &gpu
	}
	return item, nil
}

type filter struct {
	where []string
	args  []any
}

func (f *filter) add(where string, args ...any) {
	f.where = append(f.where, where)
	f.args = append(f.args, args...)
}

func (f *filter) sql() string {
	if len(f.where) == 0 {
		return ""
	}
	return " WHERE " + strings.Join(f.where, " AND ")
}

func searchTerm(q url.Values) (string, error) {
	term := strings.TrimSpace(q.Get("q"))
	if term != "" && !validText(term, maxField) {
		return "", invalid("q must be at most 200 characters")
	}
	return term, nil
}

func (s *server) listReports(w http.ResponseWriter, r *http.Request) error {
	columns := map[string]string{"state": "state", "status": "status", "program_id": "program_id", "os": "os",
		"channel": "build_channel", "build": "build_tag", "gpu": "gpu_name", "gpu_vendor": "gpu_vendor", "kind": "kind", "game_state": "game_state"}
	choices := map[string]map[string]string{
		"pinned": {"yes": "r.pinned", "no": "NOT r.pinned"},
		"issue":  {"yes": "r.issue<>''", "no": "r.issue=''"},
	}
	allowed := []string{"problem", "pinned", "issue", "q", "limit", "offset"}
	for name := range columns {
		allowed = append(allowed, name)
	}
	q, err := params(r, allowed...)
	if err != nil {
		return err
	}
	limit, offset, err := bounds(q)
	if err != nil {
		return err
	}
	var f filter
	for name, column := range columns {
		if q.Has(name) {
			f.add("r."+column+"=?", q.Get(name))
		}
	}
	for name, choice := range choices {
		if where, found := choice[q.Get(name)]; found {
			f.add(where)
		} else if q.Has(name) {
			return invalid(name + " must be yes or no")
		}
	}
	if q.Get("problem") == "none" {
		f.add("r.problem_id IS NULL")
	} else if q.Has("problem") {
		id, err := strconv.ParseInt(q.Get("problem"), 10, 64)
		if err != nil {
			return invalid("problem must be a number or none")
		}
		f.add("r.problem_id=?", id)
	}
	term, err := searchTerm(q)
	if err != nil {
		return err
	}
	if term != "" {
		f.add(`(instr(lower(r.id||' '||r.description||' '||r.game_title||' '||r.program_id||' '||r.gpu_name||' '||r.build_tag||' '||
		    r.build_commit),lower(?))>0 OR EXISTS (SELECT 1 FROM notes n WHERE n.report_id=r.id AND instr(lower(n.text),lower(?))>0))`,
			term, term)
	}
	rows, err := s.db.QueryContext(r.Context(), reportColumns+" FROM reports r"+f.sql()+
		" ORDER BY r.registered_at DESC, r.id LIMIT ? OFFSET ?", append(f.args, limit+1, offset)...)
	if err != nil {
		return err
	}
	defer rows.Close()
	items := []reportItem{}
	for rows.Next() {
		item, err := s.scanReport(rows)
		if err != nil {
			return err
		}
		items = append(items, item)
	}
	if err := rows.Err(); err != nil {
		return err
	}
	replyPage(w, "reports", items, limit, offset)
	return nil
}

type note struct {
	ID        int64  `json:"id"`
	Author    string `json:"author"`
	Text      string `json:"text"`
	CreatedAt string `json:"created_at"`
}

type problemRef struct {
	ID     int64  `json:"id"`
	Title  string `json:"title"`
	Reason string `json:"reason"`
	Status string `json:"status"`
}

type reportDetail struct {
	reportItem
	Summary   json.RawMessage `json:"summary"`
	FileCount int             `json:"file_count"`
	Notes     []note          `json:"notes"`
	Problem   *problemRef     `json:"problem"`
}

func (s *server) report(ctx context.Context, id string) (reportDetail, error) {
	detail := reportDetail{Notes: []note{}}
	var raw string
	item, err := s.scanReport(s.db.QueryRowContext(ctx, reportColumns+
		", r.summary, (SELECT count(*) FROM files f WHERE f.report_id=r.id) FROM reports r WHERE r.id=?", id), &raw, &detail.FileCount)
	if err != nil {
		return detail, err
	}
	detail.reportItem, detail.Summary = item, json.RawMessage(raw)
	if item.ProblemID != nil {
		var p problemRef
		if err := s.db.QueryRowContext(ctx, "SELECT id, title, reason, status FROM problems WHERE id=?", *item.ProblemID).
			Scan(&p.ID, &p.Title, &p.Reason, &p.Status); err != nil {
			return detail, err
		}
		detail.Problem = &p
	}
	rows, err := s.db.QueryContext(ctx, "SELECT id, author, text, created_at FROM notes WHERE report_id=? ORDER BY id", id)
	if err != nil {
		return detail, err
	}
	defer rows.Close()
	for rows.Next() {
		var n note
		var at int64
		if err := rows.Scan(&n.ID, &n.Author, &n.Text, &at); err != nil {
			return detail, err
		}
		n.CreatedAt = timestamp(at)
		detail.Notes = append(detail.Notes, n)
	}
	return detail, rows.Err()
}

func (s *server) replyReport(w http.ResponseWriter, r *http.Request, status int) error {
	detail, err := s.report(r.Context(), r.PathValue("id"))
	if err != nil {
		return err
	}
	reply(w, status, detail)
	return nil
}

func (s *server) getReport(w http.ResponseWriter, r *http.Request) error {
	return s.replyReport(w, r, 200)
}

// change runs one edit under the lock that uploads, eviction and the reader use.
func (s *server) change(r *http.Request, edit func(context.Context, *sql.Tx) error) error {
	ctx := context.WithoutCancel(r.Context())
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.write(ctx, func(tx *sql.Tx) error { return edit(ctx, tx) })
}

func expectOne(result sql.Result, err error) error {
	if err != nil {
		return err
	}
	if n, err := result.RowsAffected(); err != nil || n != 0 {
		return err
	}
	return errNotFound
}

type labels struct {
	Status *string `json:"status"`
	Issue  *string `json:"issue"`
}

func (l labels) check() error {
	if l.Status != nil && !slices.Contains(statuses, *l.Status) {
		return invalid("status must be new, investigating, fixed or ignored")
	}
	if l.Issue != nil && *l.Issue != "" && !issuePattern.MatchString(*l.Issue) {
		return invalid("issue must be a GitHub issue or pull request URL, or empty")
	}
	return nil
}

func (s *server) editReport(w http.ResponseWriter, r *http.Request) error {
	var edit struct {
		labels
		Pinned    *bool           `json:"pinned"`
		ProblemID json.RawMessage `json:"problem_id"`
	}
	if err := readEdit(r, &edit); err != nil {
		return err
	}
	if err := edit.check(); err != nil {
		return err
	}
	var target sql.NullInt64
	if edit.ProblemID != nil && string(edit.ProblemID) != "null" {
		if err := json.Unmarshal(edit.ProblemID, &target.Int64); err != nil {
			return invalid("problem_id must be a number or null")
		}
		target.Valid = true
	}
	id := r.PathValue("id")
	err := s.change(r, func(ctx context.Context, tx *sql.Tx) error {
		if err := expectOne(tx.ExecContext(ctx, `UPDATE reports SET status=coalesce(?,status), issue=coalesce(?,issue),
		    pinned=coalesce(?,pinned) WHERE id=?`, edit.Status, edit.Issue, edit.Pinned, id)); err != nil {
			return err
		}
		if edit.ProblemID == nil {
			return nil
		}
		if err := problemExists(ctx, tx, target); err != nil {
			return err
		}
		return moveReports(ctx, tx, []string{id}, target)
	})
	if err != nil {
		return err
	}
	return s.replyReport(w, r, 200)
}

func problemExists(ctx context.Context, tx *sql.Tx, id sql.NullInt64) error {
	if !id.Valid {
		return nil
	}
	var found bool
	if err := tx.QueryRowContext(ctx, "SELECT EXISTS (SELECT 1 FROM problems WHERE id=?)", id).Scan(&found); err != nil {
		return err
	}
	if !found {
		return errNotFound
	}
	return nil
}

func (s *server) removeReport(w http.ResponseWriter, r *http.Request) error {
	id := r.PathValue("id")
	ctx := context.WithoutCancel(r.Context())
	s.mu.Lock()
	defer s.mu.Unlock()
	if _, _, err := s.findUpload(ctx, "id=?", id); err != nil {
		return err
	}
	if err := s.deleteReport(ctx, id); err != nil {
		return err
	}
	log.Printf("%s: deleted from the dashboard", id)
	w.WriteHeader(204)
	return nil
}

func (s *server) addNote(w http.ResponseWriter, r *http.Request) error {
	var edit struct {
		Text string `json:"text"`
	}
	if err := readEdit(r, &edit); err != nil {
		return err
	}
	if !validText(edit.Text, maxNote) {
		return invalid("text must have 1 to 10000 characters")
	}
	err := s.change(r, func(ctx context.Context, tx *sql.Tx) error {
		return expectOne(tx.ExecContext(ctx, "INSERT INTO notes (report_id, author, text, created_at) SELECT id,?,?,? FROM reports WHERE id=?",
			person(r), clean(edit.Text, maxNote), s.now().Unix(), r.PathValue("id")))
	})
	if err != nil {
		return err
	}
	return s.replyReport(w, r, 201)
}

func (s *server) removeNote(w http.ResponseWriter, r *http.Request) error {
	n, err := pathNumber(r, "note")
	if err != nil {
		return err
	}
	if err := s.change(r, func(ctx context.Context, tx *sql.Tx) error {
		return expectOne(tx.ExecContext(ctx, "DELETE FROM notes WHERE id=? AND report_id=?", n, r.PathValue("id")))
	}); err != nil {
		return err
	}
	w.WriteHeader(204)
	return nil
}

func (s *server) listFiles(w http.ResponseWriter, r *http.Request) error {
	q, err := params(r, "prefix", "limit", "offset")
	if err != nil {
		return err
	}
	limit, offset, err := bounds(q)
	if err != nil {
		return err
	}
	if _, _, err := s.findUpload(r.Context(), "id=?", r.PathValue("id")); err != nil {
		return err
	}
	prefix := q.Get("prefix")
	rows, err := s.db.QueryContext(r.Context(), `SELECT path, bytes, packed, type FROM files WHERE report_id=?
	    AND substr(path,1,length(?))=? ORDER BY path LIMIT ? OFFSET ?`, r.PathValue("id"), prefix, prefix, limit+1, offset)
	if err != nil {
		return err
	}
	defer rows.Close()
	type file struct {
		Path   string `json:"path"`
		Bytes  int64  `json:"bytes"`
		Packed int64  `json:"packed_bytes"`
		Type   string `json:"type"`
	}
	files := []file{}
	for rows.Next() {
		var f file
		if err := rows.Scan(&f.Path, &f.Bytes, &f.Packed, &f.Type); err != nil {
			return err
		}
		files = append(files, f)
	}
	if err := rows.Err(); err != nil {
		return err
	}
	replyPage(w, "files", files, limit, offset)
	return nil
}

func attachment(w http.ResponseWriter, name string) {
	w.Header().Set("Content-Disposition", mime.FormatMediaType("attachment", map[string]string{"filename": name}))
}

type storedFile struct {
	io.Reader
	size int64
	kind string
	zip  *os.File
}

// openStored unpacks one file from the position the reader recorded. The ZIP directory is not parsed again, and the
// output can't grow past the size the reader proved.
func (s *server) openStored(ctx context.Context, id, name string) (*storedFile, error) {
	var f storedFile
	var packed, offset int64
	var deflated bool
	err := s.db.QueryRowContext(ctx, "SELECT bytes, packed, offset, deflated, type FROM files WHERE report_id=? AND path=?", id, name).
		Scan(&f.size, &packed, &offset, &deflated, &f.kind)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, errNotFound
	}
	if err != nil {
		return nil, err
	}
	if f.zip, err = s.openZIP(id); err != nil {
		return nil, err
	}
	var body io.Reader = io.NewSectionReader(f.zip, offset, packed)
	if deflated {
		body = flate.NewReader(body)
	}
	f.Reader = io.LimitReader(body, f.size)
	return &f, nil
}

func (s *server) serveFile(w http.ResponseWriter, r *http.Request) error {
	q, err := params(r, "download")
	if err != nil {
		return err
	}
	name := r.PathValue("path")
	file, err := s.openStored(r.Context(), r.PathValue("id"), name)
	if err != nil {
		return err
	}
	defer file.zip.Close()
	if !slices.Contains([]string{typeText, typePNG, typeJPEG}, file.kind) {
		file.kind = typeBinary
	}
	if file.kind == typeBinary || q.Has("download") {
		attachment(w, path.Base(name))
	}
	_ = http.NewResponseController(w).SetWriteDeadline(time.Now().Add(downloadLimit))
	w.Header().Set("Content-Type", file.kind)
	w.Header().Set("Content-Length", strconv.FormatInt(file.size, 10))
	if _, err := io.CopyN(w, file, file.size); err != nil {
		panic(http.ErrAbortHandler)
	}
	return nil
}

type logLine struct {
	Number  int    `json:"number"`
	Time    string `json:"time"`
	Class   string `json:"class"`
	Level   string `json:"level"`
	Message string `json:"message"`
}

var levels = map[string][]string{"": nil, "critical": {"Critical"}, "error": {"Error"}, "warning": {"Warning"}}

// readReportLog returns matching lines of a log: the last ones, or those before or after a line number.
func (s *server) readReportLog(w http.ResponseWriter, r *http.Request) error {
	q, err := params(r, "session", "level", "q", "before", "after", "limit")
	if err != nil {
		return err
	}
	limit, _, err := bounds(q)
	if err != nil {
		return err
	}
	name, found := map[string]string{"": currentLog, "current": currentLog, "previous": previousLog}[q.Get("session")]
	if !found {
		return invalid("session must be current or previous")
	}
	level, found := levels[q.Get("level")]
	if !found {
		return invalid("level must be critical, error or warning")
	}
	term, err := searchTerm(q)
	if err != nil {
		return err
	}
	term = strings.ToLower(term)
	before, after := math.MaxInt, 0
	for name, value := range map[string]*int{"before": &before, "after": &after} {
		if q.Has(name) {
			if *value, err = strconv.Atoi(q.Get(name)); err != nil || *value < 0 {
				return invalid(name + " must be a line number")
			}
		}
	}
	file, err := s.openStored(r.Context(), r.PathValue("id"), name)
	if err != nil {
		return err
	}
	defer file.zip.Close()
	kept, matches, total := []logLine{}, 0, 0
	more := false
	err = eachLine(bufio.NewReaderSize(file, maxLogLine), func(number int, text string) {
		total = number
		line := logLine{Number: number, Message: text}
		if match := logPattern.FindStringSubmatch(text); match != nil {
			line = logLine{number, match[1], match[2], match[3], match[4]}
		}
		if (level != nil && !slices.Contains(level, line.Level)) || (term != "" && !strings.Contains(strings.ToLower(text), term)) {
			return
		}
		matches++
		switch {
		case number <= after || number >= before:
			return
		case len(kept) == limit && q.Has("after"):
			more = true
			return
		case len(kept) == limit:
			more = true
			kept = append(kept[:0], kept[1:]...)
		}
		line.Message, line.Class = cleanLine(line.Message, maxBreakageLine), cleanLine(line.Class, maxField)
		kept = append(kept, line)
	})
	if err != nil {
		return err
	}
	reply(w, 200, map[string]any{"path": name, "bytes": file.size, "line_count": total, "match_count": matches, "more": more, "lines": kept})
	return nil
}

func (s *server) openZIP(id string) (*os.File, error) {
	file, err := os.Open(s.zipPath(id))
	if errors.Is(err, os.ErrNotExist) {
		return nil, errNotFound
	}
	return file, err
}

func (s *server) serveZIP(w http.ResponseWriter, r *http.Request) error {
	id := r.PathValue("id")
	var stored bool
	err := s.db.QueryRowContext(r.Context(), "SELECT stored FROM reports WHERE id=?", id).Scan(&stored)
	if errors.Is(err, sql.ErrNoRows) || (err == nil && !stored) {
		return errNotFound
	}
	if err != nil {
		return err
	}
	file, err := s.openZIP(id)
	if err != nil {
		return err
	}
	defer file.Close()
	_ = http.NewResponseController(w).SetWriteDeadline(time.Now().Add(downloadLimit))
	w.Header().Set("Content-Type", "application/zip")
	attachment(w, "lichii-"+id+".zip")
	http.ServeContent(w, r, "", time.Time{}, file)
	return nil
}

func timeZone(q url.Values) (*time.Location, error) {
	name := q.Get("tz")
	if name == "Local" || len(name) > 64 {
		return nil, invalid("tz must be a time zone name such as Europe/Amsterdam")
	}
	zone, err := time.LoadLocation(name)
	if err != nil {
		return nil, invalid("tz must be a time zone name such as Europe/Amsterdam")
	}
	return zone, nil
}

func (s *server) look(r *http.Request, allowed ...string) (*insight, url.Values, error) {
	q, err := params(r, append(allowed, "tz")...)
	if err != nil {
		return nil, nil, err
	}
	zone, err := timeZone(q)
	if err != nil {
		return nil, nil, err
	}
	in, err := s.insight(r.Context(), zone)
	return in, q, err
}

func (s *server) overview(w http.ResponseWriter, r *http.Request) error {
	in, _, err := s.look(r)
	if err != nil {
		return err
	}
	counts := map[string]int{"open": 0, "fixed": 0, "ignored": 0}
	for _, p := range in.problems {
		if open(p.status) {
			counts["open"]++
		} else {
			counts[p.status]++
		}
	}
	reports, causes := 0, map[int64]bool{}
	var last *string
	for _, f := range in.facts {
		if in.day(f.at) < trendDays {
			reports++
			if f.problem != 0 {
				causes[f.problem] = true
			}
		}
	}
	perDay, quiet := 0.0, false
	if len(in.facts) != 0 {
		newest := in.facts[len(in.facts)-1].at
		at := timestamp(newest)
		last = &at
		age := in.now.Sub(time.Unix(in.facts[0].at, 0)).Hours() / 24
		perDay = float64(reports) / min(trendDays, max(1, math.Ceil(age)))
		// At the usual rate, this many reports should have come in since the last one.
		quiet = perDay*in.now.Sub(time.Unix(newest, 0)).Hours()/24 >= quietAfter
	}
	reply(w, 200, map[string]any{"fix_next": in.fixNext(), "counts": counts, "days": trendDays, "reports": reports, "causes": len(causes),
		"last_report_at": last, "reports_per_day": math.Round(perDay*10) / 10, "quiet": quiet})
	return nil
}

func (s *server) listBuilds(w http.ResponseWriter, r *http.Request) error {
	builds, err := loadBuilds(r.Context(), s.db)
	if err != nil {
		return err
	}
	slices.Reverse(builds)
	reply(w, 200, map[string]any{"builds": append(buildList{}, builds[:min(len(builds), maxPage)]...)})
	return nil
}

func (s *server) listProblems(w http.ResponseWriter, r *http.Request) error {
	in, q, err := s.look(r, "status", "program_id", "gpu_vendor", "q", "sort", "limit", "offset")
	if err != nil {
		return err
	}
	limit, offset, err := bounds(q)
	if err != nil {
		return err
	}
	order, found := map[string]func(a, b problemItem) int{"": urgency, "fix_next": urgency,
		"last_seen": func(a, b problemItem) int { return cmp.Or(strings.Compare(b.LastSeen, a.LastSeen), int(b.ID-a.ID)) },
		"reports":   func(a, b problemItem) int { return cmp.Or(b.Reports-a.Reports, int(b.ID-a.ID)) }}[q.Get("sort")]
	if !found {
		return invalid("sort must be fix_next, last_seen or reports")
	}
	term, err := searchTerm(q)
	if err != nil {
		return err
	}
	term = strings.ToLower(term)
	status := q.Get("status")
	items := []problemItem{}
	for _, p := range in.problems {
		if q.Has("status") && p.status != status && !(status == "open" && open(p.status)) {
			continue
		}
		has := func(name string, value func(fact) string) bool {
			return !q.Has(name) || slices.ContainsFunc(p.facts, func(f fact) bool { return value(f) == q.Get(name) })
		}
		if !has("program_id", func(f fact) string { return f.program }) || !has("gpu_vendor", func(f fact) string { return f.vendor }) {
			continue
		}
		if term != "" && !strings.Contains(strings.ToLower(p.title+" "+p.reason+" "+p.note+" "+p.issue), term) &&
			!slices.ContainsFunc(p.facts, func(f fact) bool {
				return strings.Contains(strings.ToLower(f.id+" "+f.title+" "+f.program+" "+f.description), term)
			}) {
			continue
		}
		items = append(items, in.item(p))
	}
	slices.SortFunc(items, order)
	total := len(items)
	items = items[min(offset, total):]
	var next *int
	if len(items) > limit {
		items = items[:limit]
		end := offset + limit
		next = &end
	}
	reply(w, 200, map[string]any{"problems": items, "total": total, "next_offset": next})
	return nil
}

func (s *server) problem(r *http.Request, id int64) (problemDetail, error) {
	in, _, err := s.look(r)
	if err != nil {
		return problemDetail{}, err
	}
	i := slices.IndexFunc(in.problems, func(p *problemRow) bool { return p.id == id })
	if i < 0 {
		return problemDetail{}, errNotFound
	}
	detail := in.detail(in.problems[i])
	detail.Failure, err = s.latestFailure(r.Context(), id)
	return detail, err
}

func (s *server) replyProblem(w http.ResponseWriter, r *http.Request, status int, id int64) error {
	detail, err := s.problem(r, id)
	if err != nil {
		return err
	}
	reply(w, status, detail)
	return nil
}

func (s *server) getProblem(w http.ResponseWriter, r *http.Request) error {
	id, err := pathNumber(r, "id")
	if err != nil {
		return err
	}
	return s.replyProblem(w, r, 200, id)
}

func (s *server) editProblem(w http.ResponseWriter, r *http.Request) error {
	id, err := pathNumber(r, "id")
	if err != nil {
		return err
	}
	var edit struct {
		labels
		Title   *string `json:"title"`
		Note    *string `json:"note"`
		FixedIn *string `json:"fixed_in"`
	}
	if err := readEdit(r, &edit); err != nil {
		return err
	}
	if err := edit.check(); err != nil {
		return err
	}
	if edit.Title != nil {
		if !validText(*edit.Title, maxTitle) {
			return invalid("title must have 1 to 200 characters")
		}
		*edit.Title = cleanLine(*edit.Title, maxTitle)
	}
	if edit.Note != nil {
		*edit.Note = clean(*edit.Note, maxProblemNote)
	}
	if edit.FixedIn != nil && (edit.Status == nil || *edit.Status != "fixed" || !buildTagPattern.MatchString(*edit.FixedIn)) {
		return invalid("fixed_in must be a build tag and needs status fixed")
	}
	if err := s.change(r, func(ctx context.Context, tx *sql.Tx) error {
		if err := expectOne(tx.ExecContext(ctx, `UPDATE problems SET title=coalesce(?,title), note=coalesce(?,note),
		    issue=coalesce(?,issue) WHERE id=?`, edit.Title, edit.Note, edit.Issue, id)); err != nil || edit.Status == nil {
			return err
		}
		_, err := tx.ExecContext(ctx, "UPDATE problems SET status=?, status_at=?, fixed_in=?, reopened_in='' WHERE id=?",
			*edit.Status, s.now().Unix(), orEmpty(edit.FixedIn), id)
		return err
	}); err != nil {
		return err
	}
	return s.replyProblem(w, r, 200, id)
}

// groupReports makes a new problem from chosen reports. Choosing some of a problem's reports is how a person splits it.
func (s *server) groupReports(w http.ResponseWriter, r *http.Request) error {
	var edit struct {
		Reports []string `json:"report_ids"`
		Title   string   `json:"title"`
	}
	if err := readEdit(r, &edit); err != nil {
		return err
	}
	if len(edit.Reports) == 0 || len(edit.Reports) > maxMoved || !validText(edit.Title, maxTitle) {
		return invalid("send 1 to 500 report_ids and a title of 1 to 200 characters")
	}
	var id int64
	if err := s.change(r, func(ctx context.Context, tx *sql.Tx) (err error) {
		if id, err = s.newProblem(ctx, tx, "player", cleanLine(edit.Title, maxTitle), "Grouped by "+person(r)); err != nil {
			return err
		}
		return moveReports(ctx, tx, edit.Reports, sql.NullInt64{Int64: id, Valid: true})
	}); err != nil {
		return err
	}
	return s.replyProblem(w, r, 201, id)
}

func (s *server) mergeProblem(w http.ResponseWriter, r *http.Request) error {
	from, err := pathNumber(r, "id")
	if err != nil {
		return err
	}
	var edit struct {
		Into int64 `json:"into"`
	}
	if err := readEdit(r, &edit); err != nil {
		return err
	}
	if edit.Into == from {
		return invalid("a problem can't be merged into itself")
	}
	if err := s.change(r, func(ctx context.Context, tx *sql.Tx) error {
		for _, id := range []int64{from, edit.Into} {
			if err := problemExists(ctx, tx, sql.NullInt64{Int64: id, Valid: true}); err != nil {
				return err
			}
		}
		return mergeProblems(ctx, tx, from, edit.Into)
	}); err != nil {
		return err
	}
	return s.replyProblem(w, r, 200, edit.Into)
}
