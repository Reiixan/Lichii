package main

import (
	"cmp"
	"context"
	"database/sql"
	"fmt"
	"math"
	"regexp"
	"slices"
	"strings"
	"time"
)

const (
	trendDays     = 14
	recentDays    = 7
	barHours      = 3
	bars          = 24
	shownBuilds   = 12
	minExpected   = 3
	repositoryURL = "https://github.com/zortos293/lichii"
)

// fact is what one report adds to the counts. Its tag is the build the problem happened in, or empty when that is unknown.
type fact struct {
	id, description                 string
	problem, at                     int64
	tag, program, title, version    string
	vendor, gpu, driver, os, system string
	stored, screenshot              bool
}

type problemRow struct {
	id                                              int64
	kind, title, reason, note, status, issue, fixed string
	reopened                                        string
	statusAt                                        int64
	facts                                           []fact
}

// insight is one consistent look at every report, from which the dashboard's counts are made.
type insight struct {
	now      time.Time
	builds   buildList
	facts    []fact
	problems []*problemRow
	// game counts all reports per program and build, to tell what is new in a build.
	game map[[2]string]int
}

func (s *server) insight(ctx context.Context, zone *time.Location) (*insight, error) {
	tx, err := s.db.BeginTx(ctx, &sql.TxOptions{ReadOnly: true})
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	in := &insight{now: s.now().In(zone), game: map[[2]string]int{}}
	if in.builds, err = loadBuilds(ctx, tx); err != nil {
		return nil, err
	}
	rows, err := tx.QueryContext(ctx, `SELECT id, kind, title, reason, note, status, issue, fixed_in, reopened_in, status_at FROM problems`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	byID := map[int64]*problemRow{}
	for rows.Next() {
		p := &problemRow{}
		if err := rows.Scan(&p.id, &p.kind, &p.title, &p.reason, &p.note, &p.status, &p.issue, &p.fixed, &p.reopened, &p.statusAt); err != nil {
			return nil, err
		}
		byID[p.id] = p
		in.problems = append(in.problems, p)
	}
	if err := rows.Err(); err != nil {
		return nil, err
	}
	rows, err = tx.QueryContext(ctx, `SELECT r.id, r.description, coalesce(r.problem_id,0), r.registered_at, coalesce(r.failed_build, r.build_tag), r.program_id,
	    r.game_title, r.game_version, r.gpu_vendor, r.gpu_name, r.gpu_driver, r.os, r.os_version, r.stored,
	    `+hasScreenshot+` FROM reports r ORDER BY r.registered_at, r.id`)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	for rows.Next() {
		var f fact
		if err := rows.Scan(&f.id, &f.description, &f.problem, &f.at, &f.tag, &f.program, &f.title, &f.version, &f.vendor, &f.gpu,
			&f.driver, &f.os, &f.system, &f.stored, &f.screenshot); err != nil {
			return nil, err
		}
		in.facts = append(in.facts, f)
		in.game[[2]string{f.program, f.tag}]++
		if p := byID[f.problem]; p != nil {
			p.facts = append(p.facts, f)
		}
	}
	return in, rows.Err()
}

type count struct {
	Name    string `json:"name"`
	Reports int    `json:"reports"`
}

func countBy(facts []fact, name func(fact) string) []count {
	counts := map[string]int{}
	for _, f := range facts {
		if key := name(f); key != "" {
			counts[key]++
		}
	}
	list := make([]count, 0, len(counts))
	for key, n := range counts {
		list = append(list, count{key, n})
	}
	slices.SortFunc(list, func(a, b count) int { return cmp.Or(b.Reports-a.Reports, strings.Compare(a.Name, b.Name)) })
	return list
}

type gameRef struct {
	ProgramID string `json:"program_id"`
	Title     string `json:"title"`
}

type buildRange struct {
	Count int    `json:"count"`
	First *build `json:"first"`
	Last  *build `json:"last"`
	// Unknown is how many reports don't say which build the problem happened in.
	Unknown int `json:"unknown"`
}

// startedIn is the first build with a problem, given only when older builds would very likely have shown it.
type startedIn struct {
	Build build `json:"build"`
	// Previous is the newest older build that sent reports about the same game, and none about this problem.
	Previous        build `json:"previous_build"`
	PreviousReports int   `json:"previous_build_reports"`
	// OlderReports is how many reports about this game all older builds sent, none of them about this problem.
	OlderReports int    `json:"older_reports"`
	CompareURL   string `json:"compare_url"`
}

type problemItem struct {
	ID         int64      `json:"id"`
	Title      string     `json:"title"`
	Kind       string     `json:"kind"`
	Happened   string     `json:"happened"`
	Reason     string     `json:"reason"`
	Note       string     `json:"note"`
	Status     string     `json:"status"`
	StatusAt   string     `json:"status_at"`
	FixedIn    string     `json:"fixed_in"`
	ReopenedIn string     `json:"reopened_in"`
	Issue      string     `json:"issue"`
	Game       *gameRef   `json:"game"`
	Reports    int        `json:"reports"`
	Today      int        `json:"reports_today"`
	Recent     int        `json:"reports_7_days"`
	Days       []int      `json:"days"`
	FirstSeen  string     `json:"first_seen"`
	LastSeen   string     `json:"last_seen"`
	Builds     buildRange `json:"builds"`
	StartedIn  *startedIn `json:"started_in"`
	Vendors    []count    `json:"gpu_vendors"`
	ZIPs       int        `json:"zips"`
}

// happened is the short word the dashboard shows for a kind.
func happened(kind string) string {
	switch kind {
	case "crash", "device_lost", "out_of_memory", "game_error", "unreachable":
		return "crashed"
	case "gpu_stopped", "stuck":
		return "froze"
	case "loading":
		return "stuck_at_loading"
	}
	return "player_report"
}

// day is how many calendar days before today a time was, in the viewer's time zone.
func (in *insight) day(at int64) int {
	y, m, d := in.now.Date()
	today := time.Date(y, m, d, 12, 0, 0, 0, time.UTC)
	y, m, d = time.Unix(at, 0).In(in.now.Location()).Date()
	return int(today.Sub(time.Date(y, m, d, 12, 0, 0, 0, time.UTC)).Hours() / 24)
}

func (in *insight) item(p *problemRow) problemItem {
	item := problemItem{ID: p.id, Title: p.title, Kind: p.kind, Happened: happened(p.kind), Reason: p.reason, Note: p.note, Status: p.status,
		StatusAt: timestamp(p.statusAt), FixedIn: p.fixed, ReopenedIn: p.reopened, Issue: p.issue, Reports: len(p.facts),
		Days: make([]int, trendDays), Vendors: countBy(p.facts, func(f fact) string { return f.vendor })}
	if len(p.facts) == 0 {
		return item
	}
	for _, f := range p.facts {
		ago := in.day(f.at)
		if ago <= 0 {
			item.Today++
		}
		if ago < recentDays {
			item.Recent++
		}
		if ago < trendDays {
			item.Days[trendDays-1-max(0, ago)]++
		}
		if f.stored {
			item.ZIPs++
		}
	}
	item.FirstSeen, item.LastSeen = timestamp(p.facts[0].at), timestamp(p.facts[len(p.facts)-1].at)
	if program := in.mainGame(p); program != "" {
		item.Game = &gameRef{program, in.gameTitle(p.facts, program)}
	}
	counts := in.countBuilds(p)
	item.Builds.Unknown = counts[""]
	for i, b := range in.builds {
		if counts[b.Tag] == 0 {
			continue
		}
		item.Builds.Count++
		if item.Builds.First == nil {
			item.Builds.First = &in.builds[i]
		}
		item.Builds.Last = &in.builds[i]
	}
	item.StartedIn = in.startedIn(p, counts)
	return item
}

func (in *insight) mainGame(p *problemRow) string {
	if games := countBy(p.facts, func(f fact) string { return f.program }); len(games) != 0 {
		return games[0].Name
	}
	return ""
}

func (in *insight) gameTitle(facts []fact, program string) string {
	titles := countBy(facts, func(f fact) string {
		if f.program != program {
			return ""
		}
		return f.title
	})
	if len(titles) == 0 {
		return ""
	}
	return titles[0].Name
}

func (in *insight) countBuilds(p *problemRow) map[string]int {
	counts := map[string]int{}
	for _, f := range p.facts {
		counts[f.tag]++
	}
	return counts
}

var commitPattern = regexp.MustCompile(`^[0-9a-f]{7,40}$`)

// startedIn compares releases only. From the first build with the problem on, it takes the problem's share of the
// game's reports. If older builds had the same share, they would have sent share × reports of it. When that is at
// least minExpected and they sent none, the problem started in that build.
func (in *insight) startedIn(p *problemRow, counts map[string]int) *startedIn {
	program := in.mainGame(p)
	// A report with an unknown build could be from an older one.
	if program == "" || counts[""] > 0 {
		return nil
	}
	onlyStable, dated := true, true
	for _, b := range in.builds {
		if b.released() && counts[b.Tag] > 0 {
			onlyStable = onlyStable && b.number > 0
			dated = dated && b.DateFrom == dateRelease
		}
	}
	if !onlyStable && !dated {
		return nil
	}
	var found *startedIn
	var previous *build
	previousReports, older, these, all := 0, 0, 0, 0
	for i, b := range in.builds {
		if !b.released() || (onlyStable && b.number == 0) || (!onlyStable && b.DateFrom != dateRelease) {
			continue
		}
		reports := in.game[[2]string{program, b.Tag}]
		if found == nil && counts[b.Tag] == 0 {
			if reports > 0 {
				previous, previousReports, older = &in.builds[i], reports, older+reports
			}
			continue
		}
		if found == nil {
			if previous == nil {
				return nil
			}
			found = &startedIn{Build: b, Previous: *previous, PreviousReports: previousReports, OlderReports: older}
		}
		these += counts[b.Tag]
		all += reports
	}
	if found == nil || all == 0 || float64(older)*float64(these)/float64(all) < minExpected {
		return nil
	}
	if from, to := found.Previous.Commit, found.Build.Commit; commitPattern.MatchString(from) && commitPattern.MatchString(to) {
		found.CompareURL = repositoryURL + "/compare/" + from + "..." + to
	}
	return found
}

type buildCount struct {
	build
	Reports int `json:"reports"`
	Other   int `json:"other_reports"`
}

type bar struct {
	From    string `json:"from"`
	Reports int    `json:"reports"`
}

type screenshotRef struct {
	ReportID    string `json:"report_id"`
	Description string `json:"description"`
}

type problemDetail struct {
	problemItem
	BuildCounts  []buildCount   `json:"build_counts"`
	GPUs         []count        `json:"gpus"`
	Drivers      []count        `json:"drivers"`
	Systems      []count        `json:"systems"`
	GameVersions []count        `json:"game_versions"`
	Hours        []bar          `json:"three_hour_bars"`
	Screenshot   *screenshotRef `json:"screenshot"`
	Failure      *latestFailure `json:"failure"`
}

func (in *insight) detail(p *problemRow) problemDetail {
	d := problemDetail{problemItem: in.item(p), BuildCounts: []buildCount{},
		GPUs:    countBy(p.facts, func(f fact) string { return f.gpu }),
		Drivers: countBy(p.facts, func(f fact) string { return strings.TrimSpace(f.vendor + " " + f.driver) }),
		Systems: countBy(p.facts, func(f fact) string { return cmp.Or(f.system, f.os) }),
		GameVersions: countBy(p.facts, func(f fact) string {
			return f.version
		})}
	total := map[string]int{}
	for _, f := range in.facts {
		total[f.tag]++
	}
	counts := in.countBuilds(p)
	for _, b := range in.builds {
		if counts[b.Tag] > 0 || (b.released() && total[b.Tag] > 0) {
			d.BuildCounts = append(d.BuildCounts, buildCount{b, counts[b.Tag], total[b.Tag] - counts[b.Tag]})
		}
	}
	// Keep two builds from before the problem for comparison, and at most the newest shownBuilds.
	first := slices.IndexFunc(d.BuildCounts, func(b buildCount) bool { return b.Reports > 0 })
	d.BuildCounts = d.BuildCounts[max(0, first-2, len(d.BuildCounts)-shownBuilds):]

	y, m, day := in.now.Date()
	start := time.Date(y, m, day-bars*barHours/24+1, 0, 0, 0, 0, in.now.Location())
	for i := range bars {
		d.Hours = append(d.Hours, bar{From: start.Add(time.Duration(i*barHours) * time.Hour).Format(time.RFC3339)})
	}
	for _, f := range p.facts {
		if i := int(math.Floor(time.Unix(f.at, 0).Sub(start).Hours() / barHours)); i >= 0 && i < bars {
			d.Hours[i].Reports++
		}
		if f.screenshot {
			d.Screenshot = &screenshotRef{f.id, f.description}
		}
	}
	return d
}

func open(status string) bool { return status == "new" || status == "investigating" }

// urgency sorts problems by what to fix next: most reports in the last 7 days, then today, then the latest report.
func urgency(a, b problemItem) int {
	return cmp.Or(b.Recent-a.Recent, b.Today-a.Today, strings.Compare(b.LastSeen, a.LastSeen), int(b.ID-a.ID))
}

type fixNext struct {
	Problem problemDetail `json:"problem"`
	Reasons []string      `json:"reasons"`
}

// fixNext picks the most urgent new problem and says why in plain sentences. Problems someone already works on don't count.
func (in *insight) fixNext() *fixNext {
	rows := map[int64]*problemRow{}
	var fresh []problemItem
	for _, p := range in.problems {
		if p.status == "new" {
			rows[p.id] = p
			fresh = append(fresh, in.item(p))
		}
	}
	if len(fresh) == 0 {
		return nil
	}
	slices.SortFunc(fresh, urgency)
	first := fresh[0]
	why := fmt.Sprintf("%s in the last %d days", plural(first.Recent, "report"), recentDays)
	if first.Recent == 0 {
		why = fmt.Sprintf("%s, but none in the last %d days", plural(first.Reports, "report"), recentDays)
	} else {
		switch {
		case len(fresh) == 1:
			why += ", and it is the only new problem"
		case first.Recent > fresh[1].Recent:
			why += ", more than any other new problem"
		default:
			why += ", as many as the next new problem"
		}
		if first.Today > 0 {
			why += fmt.Sprintf(". %d came in today", first.Today)
		}
	}
	reasons := []string{why + "."}
	if len(first.Vendors) == 1 && first.Vendors[0].Reports == first.Reports && first.Reports >= minExpected {
		reasons = append(reasons, "All are from "+first.Vendors[0].Name+" graphics.")
	}
	if first.StartedIn != nil {
		reasons = append(reasons, fmt.Sprintf("Older builds sent %s about this game and none about this problem.",
			plural(first.StartedIn.OlderReports, "report")))
	}
	return &fixNext{in.detail(rows[first.ID]), reasons}
}

func plural(n int, word string) string {
	if n == 1 {
		return "1 " + word
	}
	return fmt.Sprintf("%d %ss", n, word)
}
