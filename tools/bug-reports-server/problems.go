package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"errors"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
)

// How a report got into its problem.
const (
	byLog         = "log"
	byPreviousLog = "previous_log"
	byState       = "state"
	byPerson      = "person"
)

// match is why a report belongs to a problem: the same game and the same failure.
type match struct {
	fingerprint, kind, title, reason string
	by, line                         string
}

var (
	ownModule    = regexp.MustCompile(`(?i)^lichii\.exe$`)
	sharedModule = regexp.MustCompile(`(?i)^(ntdll|kernel32|kernelbase|ucrtbase|msvcrt|vcruntime\w+|msvcp\w+)\.dll\+`)
)

// handlerFrames is how many of Lichii's own frames belong to its crash handler when it reports a fail-fast.
const handlerFrames = 2

// fingerprint is the same for reports of one failure in one game. Every abort() and every C++ exception ends in the
// same system code, so those also need Lichii's own part of the stack. It is empty when that part is missing.
func (b *breakage) fingerprint(program string) string {
	print := program + "|" + b.Kind + "|" + b.Key
	failFast := b.Kind == "crash" && !strings.Contains(b.Key, "+0x")
	if !failFast && !sharedModule.MatchString(b.Key) {
		return print
	}
	var own []string
	for _, f := range b.Frames {
		if ownModule.MatchString(f.Module) {
			own = append(own, f.Offset)
		}
	}
	if len(own) == 0 || (failFast && len(own) <= handlerFrames) {
		return ""
	}
	return print + "|" + strings.Join(own, " ")
}

// matchReport picks the first of: a failure in this session's log, a game that is loading or stuck now, or a failure
// that ended the previous session of the same game. Most fatal errors close Lichii, so they are only in that log. A
// report with none of these stays on its own until a person groups it.
func matchReport(program, state string, sum summary) *match {
	fromLog := func(b *breakage, by string) *match {
		print := b.fingerprint(program)
		if print == "" {
			return nil
		}
		return &match{print, b.Kind, b.Title, "Same game and same failure in the log: " + b.Title, by, b.Line}
	}
	if sum.Log != nil && sum.Log.Breakage != nil {
		return fromLog(sum.Log.Breakage, byLog)
	}
	switch state {
	case "loading":
		return &match{program + "|loading|", "loading", "Stuck at loading", "Same game, and still loading when the player reported it", byState, ""}
	case "stuck":
		return &match{program + "|stuck|", "stuck", "The game froze", "Same game, and frozen when the player reported it", byState, ""}
	}
	if p := sum.PreviousLog; p != nil && p.Breakage != nil && p.Game == program {
		return fromLog(p.Breakage, byPreviousLog)
	}
	return nil
}

func (s *server) place(ctx context.Context, tx *sql.Tx, id string, sum summary) error {
	var program, state, tag, placed, print string
	var registered int64
	if err := tx.QueryRowContext(ctx, "SELECT program_id, game_state, build_tag, matched_by, fingerprint, registered_at FROM reports WHERE id=?", id).
		Scan(&program, &state, &tag, &placed, &print, &registered); err != nil {
		return err
	}
	var name *release
	if sum.Log != nil {
		name = sum.Log.Release
	}
	info, _ := sum.Bundle["build"].(map[string]any)
	date, _ := info["date"].(string)
	if err := describeBuild(ctx, tx, tag, name, date); err != nil {
		return err
	}
	found := matchReport(program, state, sum)
	if found != nil && found.by == byPreviousLog && (placed == "" || print == found.fingerprint) {
		// The player may have updated since that session, so the report's own build could be the wrong one.
		tag = ""
		if b := sum.PreviousLog.Build; b != nil {
			tag = b.Tag
			if _, err := tx.ExecContext(ctx, "INSERT INTO builds (tag, commit_sha, channel, first_seen) VALUES (?,?,?,?) ON CONFLICT DO NOTHING",
				b.Tag, b.Commit, b.Channel, registered); err != nil {
				return err
			}
			if err := describeBuild(ctx, tx, b.Tag, sum.PreviousLog.Release, ""); err != nil {
				return err
			}
		}
		if _, err := tx.ExecContext(ctx, "UPDATE reports SET failed_build=? WHERE id=?", tag, id); err != nil {
			return err
		}
	}
	if found == nil || placed != "" {
		return nil
	}
	var problem int64
	err := tx.QueryRowContext(ctx, "SELECT problem_id FROM rules WHERE fingerprint=?", found.fingerprint).Scan(&problem)
	if errors.Is(err, sql.ErrNoRows) {
		if problem, err = s.newProblem(ctx, tx, found.kind, found.title, found.reason); err != nil {
			return err
		}
		_, err = tx.ExecContext(ctx, "INSERT INTO rules (fingerprint, problem_id) VALUES (?,?)", found.fingerprint, problem)
	}
	if err != nil {
		return err
	}
	if _, err := tx.ExecContext(ctx, "UPDATE reports SET problem_id=?, fingerprint=?, matched_by=?, matched_line=? WHERE id=?",
		problem, found.fingerprint, found.by, found.line, id); err != nil {
		return err
	}
	return s.reopen(ctx, tx, problem, tag)
}

// reopen marks a fixed problem new again when a matching report comes from the build with the fix or a newer one.
func (s *server) reopen(ctx context.Context, tx *sql.Tx, problem int64, tag string) error {
	var status, fixedIn string
	var fixedAt int64
	if err := tx.QueryRowContext(ctx, "SELECT status, fixed_in, status_at FROM problems WHERE id=?", problem).
		Scan(&status, &fixedIn, &fixedAt); err != nil {
		return err
	}
	if status != "fixed" || fixedIn == "" {
		return nil
	}
	builds, err := loadBuilds(ctx, tx)
	if err != nil {
		return err
	}
	if !builds.reaches(tag, fixedIn, fixedAt) {
		return nil
	}
	_, err = tx.ExecContext(ctx, "UPDATE problems SET status='new', status_at=?, reopened_in=? WHERE id=?", s.now().Unix(), tag, problem)
	return err
}

func (s *server) newProblem(ctx context.Context, tx *sql.Tx, kind, title, reason string) (int64, error) {
	result, err := tx.ExecContext(ctx, "INSERT INTO problems (kind, title, reason, status_at) VALUES (?,?,?,?)", kind, title, reason, s.now().Unix())
	if err != nil {
		return 0, err
	}
	return result.LastInsertId()
}

func dropEmptyProblems(ctx context.Context, tx *sql.Tx) error {
	_, err := tx.ExecContext(ctx, "DELETE FROM problems WHERE NOT EXISTS (SELECT 1 FROM reports r WHERE r.problem_id=problems.id)")
	return err
}

// moveReports puts reports in a problem by hand, or in none when target is null. A rule follows them when its old
// problem has no report left that it matched, so later reports land where the person put these.
func moveReports(ctx context.Context, tx *sql.Tx, ids []string, target sql.NullInt64) error {
	type origin struct {
		problem     int64
		fingerprint string
	}
	var origins []origin
	for _, id := range ids {
		var from sql.NullInt64
		var fingerprint string
		err := tx.QueryRowContext(ctx, "SELECT problem_id, fingerprint FROM reports WHERE id=?", id).Scan(&from, &fingerprint)
		if errors.Is(err, sql.ErrNoRows) {
			return errNotFound
		}
		if err != nil {
			return err
		}
		if o := (origin{from.Int64, fingerprint}); from.Valid && fingerprint != "" && !slices.Contains(origins, o) {
			origins = append(origins, o)
		}
		if _, err := tx.ExecContext(ctx, "UPDATE reports SET problem_id=?, matched_by=? WHERE id=?", target, byPerson, id); err != nil {
			return err
		}
	}
	if target.Valid {
		for _, o := range origins {
			if _, err := tx.ExecContext(ctx, `UPDATE rules SET problem_id=? WHERE fingerprint=? AND problem_id=? AND NOT EXISTS
			    (SELECT 1 FROM reports WHERE problem_id=? AND fingerprint=?)`, target, o.fingerprint, o.problem, o.problem, o.fingerprint); err != nil {
				return err
			}
		}
	}
	return dropEmptyProblems(ctx, tx)
}

func mergeProblems(ctx context.Context, tx *sql.Tx, from, into int64) error {
	for _, query := range []string{
		"UPDATE reports SET problem_id=? WHERE problem_id=?",
		"UPDATE rules SET problem_id=? WHERE problem_id=?",
		"UPDATE sends SET problem_id=? WHERE problem_id=?",
	} {
		if _, err := tx.ExecContext(ctx, query, into, from); err != nil {
			return err
		}
	}
	return dropEmptyProblems(ctx, tx)
}

type build struct {
	Tag     string `json:"tag"`
	Commit  string `json:"commit"`
	Channel string `json:"channel"`
	// Name is the release name from a log, empty until a report from this build was read.
	Name string `json:"name"`
	Date string `json:"date"`
	// DateFrom is release, or first_report when the real date is unknown.
	DateFrom string `json:"date_from"`

	at     int64
	number int
}

func (b build) released() bool { return b.Channel == "stable" || b.Channel == "nightly" }

// buildList is every known build, oldest first.
type buildList []build

func (l buildList) find(tag string) (build, bool) {
	if i := slices.IndexFunc(l, func(b build) bool { return b.Tag == tag }); i >= 0 {
		return l[i], true
	}
	return build{Tag: tag}, false
}

const (
	dateRelease     = "release"
	dateFirstReport = "first_report"
)

const nightlyName = "Nightly · 2 Jan 2006 · 15:04 UTC"

// describeBuild takes a build's name from its log and its date from bundle.json, or from a nightly's name.
func describeBuild(ctx context.Context, tx *sql.Tx, tag string, r *release, date string) error {
	var name string
	var at sql.NullInt64
	if r != nil && (r.Tag == tag || (r.Tag == "nightly" && strings.HasPrefix(tag, "nightly-"))) {
		name = r.Name
	}
	for _, try := range [][2]string{{nightlyName, name}, {time.RFC3339, date}} {
		if built, err := time.Parse(try[0], try[1]); err == nil {
			at = sql.NullInt64{Int64: built.Unix(), Valid: true}
		}
	}
	_, err := tx.ExecContext(ctx, "UPDATE builds SET name=iif(name='',?,name), built_at=coalesce(built_at,?) WHERE tag=?", name, at, tag)
	return err
}

var stableTag = regexp.MustCompile(`^build-([1-9][0-9]{0,8})$`)

func stableNumber(tag string) int {
	match := stableTag.FindStringSubmatch(tag)
	if match == nil {
		return 0
	}
	n, _ := strconv.Atoi(match[1])
	return n
}

func loadBuilds(ctx context.Context, db interface {
	QueryContext(context.Context, string, ...any) (*sql.Rows, error)
}) (buildList, error) {
	rows, err := db.QueryContext(ctx, "SELECT tag, commit_sha, channel, name, built_at, first_seen FROM builds")
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	var list buildList
	for rows.Next() {
		var b build
		var built sql.NullInt64
		if err := rows.Scan(&b.Tag, &b.Commit, &b.Channel, &b.Name, &built, &b.at); err != nil {
			return nil, err
		}
		b.DateFrom = dateFirstReport
		if built.Valid {
			b.at, b.DateFrom = built.Int64, dateRelease
		}
		b.number = stableNumber(b.Tag)
		list = append(list, b)
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	// A stable build can't be newer than one with a higher number, whenever its first report came in.
	slices.SortFunc(list, func(a, b build) int { return b.number - a.number })
	for i := 1; i < len(list) && list[i].number > 0; i++ {
		list[i].at = min(list[i].at, list[i-1].at)
	}
	slices.SortFunc(list, func(a, b build) int {
		switch {
		case a.at != b.at:
			return int(min(1, max(-1, a.at-b.at)))
		case a.number != b.number:
			return a.number - b.number
		}
		return strings.Compare(a.Tag, b.Tag)
	})
	for i := range list {
		list[i].Date = timestamp(list[i].at)
	}
	return list, nil
}

// reaches reports whether tag is the build with the fix or a release known to be newer. A fix build that no report came
// from yet counts as released when the problem was marked fixed.
func (l buildList) reaches(tag, fixedIn string, fixedAt int64) bool {
	if tag == fixedIn {
		return true
	}
	if a, b := stableNumber(tag), stableNumber(fixedIn); a > 0 && b > 0 {
		return a > b
	}
	from, known := l.find(tag)
	if !known || !from.released() || from.DateFrom != dateRelease {
		return false
	}
	if fix, known := l.find(fixedIn); known {
		fixedAt = fix.at
	}
	return from.at > fixedAt
}

func gpuVendor(name string) string {
	lower := strings.ToLower(name)
	for _, vendor := range []struct {
		name  string
		words []string
	}{
		{"NVIDIA", []string{"nvidia", "geforce", "quadro", "rtx", "gtx"}},
		{"AMD", []string{"amd", "radeon"}},
		{"Intel", []string{"intel", "arc", "iris"}},
		{"Apple", []string{"apple"}},
		{"Qualcomm", []string{"qualcomm", "adreno", "turnip"}},
		{"Arm", []string{"mali", "immortalis"}},
	} {
		if slices.ContainsFunc(vendor.words, func(word string) bool { return strings.Contains(lower, word) }) {
			return vendor.name
		}
	}
	if name == "" {
		return ""
	}
	return "Other"
}

// latestFailure is the newest log failure in a problem, with the report it came from.
type latestFailure struct {
	ReportID string `json:"report_id"`
	// Session is current or previous: which of the report's two logs has the line.
	Session string `json:"session"`
	// Build and OS say which symbols the offsets belong to. Build is empty when a previous session's log doesn't name it.
	Build string `json:"build"`
	OS    string `json:"os"`
	*breakage
}

func (s *server) latestFailure(ctx context.Context, problem int64) (*latestFailure, error) {
	var found latestFailure
	var by, raw string
	err := s.db.QueryRowContext(ctx, `SELECT id, matched_by, summary, coalesce(failed_build, build_tag), os FROM reports WHERE problem_id=? AND matched_line<>''
	    ORDER BY registered_at DESC, id LIMIT 1`, problem).Scan(&found.ReportID, &by, &raw, &found.Build, &found.OS)
	if errors.Is(err, sql.ErrNoRows) {
		return nil, nil
	}
	if err != nil {
		return nil, err
	}
	type digest struct {
		Breakage *breakage `json:"failure"`
	}
	var sum struct {
		Log         *digest `json:"log"`
		PreviousLog *digest `json:"previous_log"`
	}
	if err := json.Unmarshal([]byte(raw), &sum); err != nil {
		return nil, err
	}
	switch {
	case sum.Log != nil && sum.Log.Breakage != nil:
		found.Session, found.breakage = "current", sum.Log.Breakage
	case sum.PreviousLog != nil && sum.PreviousLog.Breakage != nil:
		found.Session, found.breakage = "previous", sum.PreviousLog.Breakage
	default:
		return nil, nil
	}
	return &found, nil
}
