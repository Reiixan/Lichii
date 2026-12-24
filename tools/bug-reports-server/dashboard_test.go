package main

import (
	"bytes"
	"fmt"
	"net/http"
	"os"
	"reflect"
	"slices"
	"strings"
	"testing"
	"time"
)

func dig(t *testing.T, value any, path ...any) any {
	t.Helper()
	for _, step := range path {
		switch key := step.(type) {
		case string:
			m, ok := value.(map[string]any)
			if !ok {
				t.Fatalf("no object at %v of %v", key, path)
			}
			value = m[key]
		case int:
			list, ok := value.([]any)
			if !ok || key >= len(list) {
				t.Fatalf("no item %d of %v", key, path)
			}
			value = list[key]
		}
	}
	return value
}

func (s *testServer) get(path string, steps ...any) any {
	s.t.Helper()
	return dig(s.t, s.api("GET", path, "").want(200, "").json(), steps...)
}

func (s *testServer) ids(path string) []string {
	s.t.Helper()
	ids := []string{}
	for _, item := range s.get(path, "reports").([]any) {
		ids = append(ids, item.(map[string]any)["id"].(string))
	}
	return ids
}

func set(path string, value any) func(map[string]any) {
	return func(body map[string]any) {
		section, name, found := strings.Cut(path, ".")
		if !found {
			body[path] = value
			return
		}
		body[section].(map[string]any)[name] = value
	}
}

func all(changes ...func(map[string]any)) func(map[string]any) {
	return func(body map[string]any) {
		for _, change := range changes {
			change(body)
		}
	}
}

func inBuild(tag string) func(map[string]any) {
	channel := "stable"
	if strings.HasPrefix(tag, "nightly") {
		channel = "nightly"
	}
	if strings.HasPrefix(tag, "dev") {
		channel = "dev"
	}
	return all(set("build.tag", tag), set("build.channel", channel))
}

const program = "0400486024DEC000"

func failing(message string) []byte {
	return bundle(entry{currentLog, boot(program) + critical(message)})
}

const deviceLost = "Device loss occurred! First seen at vk_scheduler.cpp:412 (f) on thread 1"

func TestReportsOnTheDashboard(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	shot := pngImage(4, 4)
	first := s.submit(bundle(entry{"screenshot.png", shot}, entry{"frame/a b#1.txt", "<b>hi</b>"}, entry{"frame/x.html", "<script>1</script>"}), nil)
	s.advance(time.Minute)
	second := s.submit(bundle(), all(set("description", "<img src=x onerror=alert(1)>\u202e"), set("platform.os", "linux"),
		set("gpu.name", "Radeon RX 7800 XT"), set("game", nil), set("state", "menu")))
	open := s.sender(randomBytes(2500))
	open.create().want(201, "")
	open.put(0).want(204, "")

	if got := s.ids("/reports"); len(got) != 3 || got[2] != first {
		t.Fatalf("reports: %v", got)
	}
	for query, want := range map[string][]string{
		"os=linux": {second}, "gpu_vendor=AMD": {second}, "state=uploading": {open.id}, "program_id=" + program + "&state=received": {first},
		"q=ONERROR": {second}, "q=" + first: {first}, "game_state=menu": {second}, "status=fixed": {}, "problem=none&state=received&limit=1": {second},
		"offset=2": {first}, "pinned=yes": {}, "issue=yes": {},
	} {
		if got := s.ids("/reports?" + query); !slices.Equal(got, want) {
			t.Errorf("%s: got %v, want %v", query, got, want)
		}
	}
	for _, query := range []string{"limit=0", "limit=201", "offset=-1", "nope=1", "os=a&os=b", "pinned=maybe", "problem=x", "q=" + strings.Repeat("a", 201)} {
		s.api("GET", "/reports?"+query, "").want(400, "invalid_request")
	}
	if got := s.get("/reports?limit=2", "next_offset"); got != 2.0 {
		t.Fatalf("next_offset: %v", got)
	}

	raw := s.api("GET", "/reports/"+second, "").want(200, "")
	if bytes.ContainsAny(raw.raw, "<>") || bytes.Contains(raw.raw, []byte("\u202e")) {
		t.Fatalf("player text is not safe: %s", raw.raw)
	}
	if got := raw.json(); got["game"] != nil || got["upload"] != nil || dig(t, got, "gpu", "vendor") != "AMD" {
		t.Fatalf("report: %v", got)
	}
	upload := map[string]any{"received_bytes": 1000.0, "last_part_at": "2026-12-23T15:01:00Z", "stopped": false}
	if got := s.get("/reports/"+open.id, "upload"); !reflect.DeepEqual(got, upload) {
		t.Fatalf("upload: %v", got)
	}
	s.advance(11 * time.Minute)
	if s.get("/reports/"+open.id, "upload", "stopped") != true {
		t.Fatal("a stopped upload still looks active")
	}

	image := s.api("GET", "/reports/"+first+"/files/screenshot.png", "").want(200, "")
	if string(image.raw) != shot || image.header.Get("Content-Type") != typePNG || image.header.Get("Content-Disposition") != "" {
		t.Fatalf("screenshot: %v", image.header)
	}
	if s.get("/reports/"+first, "has_screenshot") != true || s.get("/reports/"+second, "has_screenshot") != false {
		t.Fatal("has_screenshot is wrong")
	}
	text := s.api("GET", "/reports/"+first+"/files/frame/a%20b%231.txt", "").want(200, "")
	page := s.api("GET", "/reports/"+first+"/files/frame/x.html", "").want(200, "")
	if string(text.raw) != "<b>hi</b>" || text.header.Get("Content-Type") != typeText || page.header.Get("Content-Type") != typeBinary ||
		page.header.Get("Content-Disposition") != "attachment; filename=x.html" {
		t.Fatalf("files: %v %v", text.header, page.header)
	}
	for _, a := range []answer{image, text, page} {
		if a.header.Get("X-Content-Type-Options") != "nosniff" || a.header.Get("Content-Security-Policy") != apiPolicy {
			t.Fatalf("headers: %v", a.header)
		}
	}
	if got := s.get("/reports/"+first+"/files?prefix=frame/&limit=1", "files").([]any); len(got) != 1 || dig(t, got, 0, "path") != "frame/a b#1.txt" {
		t.Fatalf("files: %v", got)
	}
	zip := s.api("GET", "/reports/"+first+"/zip", "").want(200, "")
	if digestOf(zip.raw) != s.get("/reports/"+first, "zip", "sha256") || !strings.Contains(zip.header.Get("Content-Disposition"), first) {
		t.Fatal("the downloaded ZIP differs")
	}
	for _, path := range []string{"/files/nope", "/files/..%2f..%2freports.sqlite3", "/log"} {
		s.api("GET", "/reports/"+first+path, "").want(404, "not_found")
	}
	s.api("GET", "/reports/"+open.id+"/zip", "").want(404, "not_found")
}

func TestEditingAReport(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	id := s.submit(bundle(), nil)
	path := "/reports/" + id
	issue := "https://github.com/zortos293/lichii/issues/3790"
	got := s.api("PATCH", path, `{"status":"investigating","issue":"`+issue+`","pinned":true}`).want(200, "").json()
	if got["status"] != "investigating" || got["issue"] != issue || got["pinned"] != true {
		t.Fatalf("edited: %v", got)
	}
	if got := s.api("PATCH", path, `{"issue":""}`).want(200, "").json(); got["issue"] != "" || got["pinned"] != true {
		t.Fatalf("edited: %v", got)
	}
	for _, body := range []string{`{"status":"done"}`, `{"issue":"javascript:alert(1)"}`, `{"issue":"https://github.com.evil.example/a/b/issues/1"}`,
		`{"unknown":1}`, `{"problem_id":"x"}`, `[]`, ``, `{} {}`} {
		s.api("PATCH", path, body).want(400, "invalid_request")
	}
	do(t, "PATCH", s.dashboard.URL+"/api/v1"+path, strings.NewReader(`{}`), "Content-Type", "text/plain").want(415, "unsupported_media_type")
	s.api("PATCH", path, `{"problem_id":99}`).want(404, "not_found")
	note := s.api("POST", path+"/notes", `{"text":"Seen on \u001b[31mAMD too"}`).want(201, "").json()
	if dig(t, note, "notes", 0, "text") != "Seen on [31mAMD too" || dig(t, note, "notes", 0, "author") != "local" || note["note_count"] != 1.0 {
		t.Fatalf("note: %v", note)
	}
	if got := s.ids("/reports?q=amd+too"); !slices.Equal(got, []string{id}) {
		t.Fatalf("search in notes: %v", got)
	}
	s.api("POST", path+"/notes", `{"text":" "}`).want(400, "invalid_request")
	s.api("POST", "/reports/LR-0000-0000/notes", `{"text":"x"}`).want(404, "not_found")
	s.api("DELETE", fmt.Sprintf("%s/notes/%v", path, dig(t, note, "notes", 0, "id")), "").want(204, "")
	s.api("DELETE", path+"/notes/99", "").want(404, "not_found")
	s.api("DELETE", path, "").want(204, "")
	s.api("GET", path, "").want(404, "not_found")
	if !gone(s.zipPath(id)) {
		t.Fatal("the deleted report's ZIP is still there")
	}
}

func TestLogReader(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	var text strings.Builder
	for n := 1; n <= 500; n++ {
		level := "Info"
		if n%100 == 0 {
			level = "Error"
		}
		fmt.Fprintf(&text, "[%4d.000000] HW.GPU <%s> a/b.cpp:1:F: line %d\n", n, level, n)
	}
	text.WriteString("a line without a header \x1b")
	id := s.submit(bundle(entry{previousLog, text.String()}), nil)
	path := "/reports/" + id + "/log?session=previous"
	numbers := func(query string) []float64 {
		list := []float64{}
		for _, line := range s.get(path+query, "lines").([]any) {
			list = append(list, line.(map[string]any)["number"].(float64))
		}
		return list
	}
	for query, want := range map[string][]float64{"&limit=2": {500, 501}, "&limit=2&before=500": {498, 499}, "&limit=2&after=10": {11, 12},
		"&level=error": {100, 200, 300, 400, 500}, "&q=LINE+49&limit=3": {497, 498, 499}, "&level=critical": {}} {
		if got := numbers(query); !slices.Equal(got, want) {
			t.Errorf("%s: got %v, want %v", query, got, want)
		}
	}
	got := s.get(path + "&level=error&after=100&limit=1")
	want := map[string]any{"path": previousLog, "bytes": float64(text.Len()), "line_count": 501.0, "match_count": 5.0, "more": true,
		"lines": []any{map[string]any{"number": 200.0, "time": "200.000000", "class": "HW.GPU", "level": "Error", "message": "line 200"}}}
	if !reflect.DeepEqual(got, want) {
		t.Fatalf("log: %v", got)
	}
	if got := s.get(path+"&limit=1", "lines", 0, "message"); got != "a line without a header" {
		t.Fatalf("last line: %q", got)
	}
	s.api("GET", path+"&level=info", "").want(400, "invalid_request")
	s.api("GET", "/reports/"+id+"/log?session=x", "").want(400, "invalid_request")
}

func TestGrouping(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	problem := func(id string) any { return s.get("/reports/"+id, "problem_id") }
	a := s.submit(failing(deviceLost), nil)
	b := s.submit(failing(strings.ReplaceAll(deviceLost, "412", "500")), nil)
	if problem(a) == nil || problem(a) != problem(b) || s.get("/reports/"+a, "matched_by") != "log" {
		t.Fatal("the same failure was not grouped")
	}
	otherGame := s.submit(failing(deviceLost), set("game.program_id", "0400C3F00006E000"))
	otherFile := s.submit(failing(strings.ReplaceAll(deviceLost, "vk_scheduler", "vk_swapchain")), nil)
	loading := s.submit(bundle(), set("state", "loading"))
	stuck := s.submit(bundle(), set("state", "stuck"))
	seen := []any{problem(a)}
	for _, id := range []string{otherGame, otherFile, loading, stuck} {
		if slices.Contains(seen, problem(id)) || problem(id) == nil {
			t.Fatalf("%s was grouped with something else", id)
		}
		seen = append(seen, problem(id))
	}
	previous := func(id string) []byte { return bundle(entry{previousLog, boot(id) + critical(deviceLost)}) }
	restarted := s.submit(previous(program), nil)
	if problem(restarted) != problem(a) || s.get("/reports/"+restarted, "matched_by") != "previous_log" {
		t.Fatal("a crash in the previous session was not matched")
	}
	lone := []string{s.submit(previous("0400000000000001"), nil), s.submit(failing("Unimplemented format"), nil)}
	for _, id := range lone {
		if problem(id) != nil {
			t.Fatalf("%s was grouped without a reason", id)
		}
	}

	made := s.api("POST", "/problems", fmt.Sprintf(`{"report_ids":["%s","%s"],"title":"Fog is too thick"}`, lone[0], lone[1])).want(201, "").json()
	if made["reports"] != 2.0 || made["happened"] != "player_report" || made["title"] != "Fog is too thick" || made["reason"] != "Grouped by local" {
		t.Fatalf("made: %v", made)
	}
	s.api("POST", "/problems", `{"report_ids":["LR-0000-0000"],"title":"x"}`).want(404, "not_found")
	s.api("POST", "/problems", `{"report_ids":[],"title":"x"}`).want(400, "invalid_request")

	// A merge keeps both rules, so later reports with either failure join the merged problem.
	target := fmt.Sprintf(`{"into":%v}`, problem(a))
	from := fmt.Sprintf("/problems/%v", problem(otherFile))
	s.api("POST", from+"/merge", target).want(200, "")
	s.api("GET", from, "").want(404, "not_found")
	s.api("POST", fmt.Sprintf("/problems/%v/merge", problem(a)), target).want(400, "invalid_request")
	s.api("POST", fmt.Sprintf("/problems/%v/merge", problem(a)), `{"into":99}`).want(404, "not_found")
	later := s.submit(failing(strings.ReplaceAll(deviceLost, "vk_scheduler", "vk_swapchain")), nil)
	if problem(otherFile) != problem(a) || problem(later) != problem(a) {
		t.Fatal("the merge did not hold")
	}
	// Splitting every report of one failure out again takes its rule along. Splitting only some does not.
	split := s.api("POST", "/problems", fmt.Sprintf(`{"report_ids":["%s","%s"],"title":"Swapchain"}`, otherFile, later)).want(201, "").json()
	if got := problem(s.submit(failing(strings.ReplaceAll(deviceLost, "vk_scheduler", "vk_swapchain")), nil)); got != split["id"] {
		t.Fatalf("a later report went to %v, not to %v", got, split["id"])
	}
	s.api("POST", "/problems", fmt.Sprintf(`{"report_ids":["%s"],"title":"Only one"}`, b)).want(201, "")
	if problem(s.submit(failing(deviceLost), nil)) != problem(a) || problem(b) == problem(a) {
		t.Fatal("splitting one report moved the rule")
	}

	s.api("PATCH", "/reports/"+a, fmt.Sprintf(`{"problem_id":%v}`, problem(b))).want(200, "")
	if problem(a) != problem(b) || s.get("/reports/"+a, "matched_by") != "person" {
		t.Fatal("moving a report failed")
	}
	id := problem(loading)
	s.api("PATCH", "/reports/"+loading, `{"problem_id":null}`).want(200, "")
	s.api("GET", fmt.Sprintf("/problems/%v", id), "").want(404, "not_found")
	id = problem(stuck)
	s.api("DELETE", "/reports/"+stuck, "").want(204, "")
	s.api("GET", fmt.Sprintf("/problems/%v", id), "").want(404, "not_found")
}

func TestSharedCrashCodeNeedsTheSameStack(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	problem := func(message string) any {
		return s.get("/reports/"+s.submit(failing("Host crash: "+message), nil), "problem_id")
	}
	abort := `abort() on thread %d ""; stack: lichii.exe+0x10 lichii.exe+0x20 ucrtbase.dll+0x%d%s`
	thrown := `unhandled exception 0xe06d7363 at KERNELBASE.dll+0x5f on thread 7 "", info 0x0 0x0; stack: KERNELBASE.dll+0x5f%s`
	var seen []any
	for _, message := range []string{
		fmt.Sprintf(abort, 1, 1, " lichii.exe+0x30 lichii.exe+0x40"), fmt.Sprintf(abort, 1, 1, " lichii.exe+0x31 lichii.exe+0x40"),
		fmt.Sprintf(thrown, " lichii.exe+0x30"), fmt.Sprintf(thrown, " lichii.exe+0x31"),
		`unhandled exception 0xc0000005 at lichii.exe+0x50 on thread 7 "", info 0x0 0x0; stack: lichii.exe+0x50 lichii.exe+0x60`,
	} {
		got := problem(message)
		if got == nil || slices.Contains(seen, got) {
			t.Fatalf("%s: problem %v after %v", message, got, seen)
		}
		seen = append(seen, got)
	}
	// Another thread number and another version of a Windows file don't matter. Where a crash is in Lichii's own code,
	// its address is enough.
	if got := problem(fmt.Sprintf(abort, 2, 9, " lichii.exe+0x30 lichii.exe+0x40")); got != seen[0] {
		t.Fatalf("the same abort went to %v, not %v", got, seen[0])
	}
	if got := problem(`unhandled exception 0xc0000005 at lichii.exe+0x50 on thread 7 "", info 0x0 0x0; stack: lichii.exe+0x50 lichii.exe+0x61`); got != seen[4] {
		t.Fatalf("the same crash went to %v, not %v", got, seen[4])
	}
	for _, message := range []string{fmt.Sprintf(abort, 1, 1, ""), fmt.Sprintf(thrown, "")} {
		if got := problem(message); got != nil {
			t.Fatalf("%s: grouped into %v without a stack", message, got)
		}
	}
}

func nightly(day int) (string, func(string) []byte) {
	tag := fmt.Sprintf("nightly-%010x", day)
	return tag, func(message string) []byte {
		log := fmt.Sprintf("[   0.100000] Frontend <Info> a/b.cpp:246:Log: Release: Nightly · %d Dec 2026 · 01:00 UTC | nightly | x\n", day) + boot(program)
		if message != "" {
			log += critical(message)
		}
		return bundle(entry{currentLog, log})
	}
}

func TestStartedInAndFixNext(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	send := func(day, count int, message string, change func(map[string]any)) (id string) {
		tag, zip := nightly(day)
		if change == nil {
			change = func(map[string]any) {}
		}
		for range count {
			id = s.submit(zip(message), all(inBuild(tag), set("build.commit", tag[8:]), change))
		}
		return id
	}
	if s.get("/overview", "fix_next") != nil {
		t.Fatal("something to fix on an empty server")
	}
	// The 23 December nightly is seen first, so only its name puts it after the others.
	last := send(23, 1, deviceLost, nil)
	path := fmt.Sprintf("/problems/%v", s.get("/reports/"+last, "problem_id"))
	send(21, 2, "", nil)
	send(22, 1, deviceLost, nil)
	if got := s.get(path, "started_in"); got != nil {
		t.Fatalf("two older reports are not enough: %v", got)
	}
	send(20, 2, "GPU unresponsive: x", nil)
	started := s.get(path, "started_in").(map[string]any)
	if dig(t, started, "build", "name") != "Nightly · 22 Dec 2026 · 01:00 UTC" || dig(t, started, "previous_build", "date") != "2026-12-21T01:00:00Z" ||
		started["older_reports"] != 4.0 || started["previous_build_reports"] != 2.0 ||
		started["compare_url"] != repositoryURL+"/compare/0000000015...0000000016" {
		t.Fatalf("started_in: %v", started)
	}
	// A stable build without a date can't be placed between nightlies, so there is no claim either way.
	stable := s.submit(failing(deviceLost), inBuild("build-731"))
	if got := s.get(path, "started_in"); got != nil {
		t.Fatalf("claimed a start with an undated build: %v", got)
	}
	s.api("DELETE", "/reports/"+stable, "").want(204, "")

	overview := s.get("/overview?tz=Europe/Amsterdam").(map[string]any)
	// Both problems have 2 reports from today, so the one with the latest report comes first.
	if dig(t, overview, "fix_next", "problem", "kind") != "gpu_stopped" || overview["reports"] != 6.0 || overview["causes"] != 2.0 ||
		dig(t, overview, "counts", "open") != 2.0 || overview["quiet"] != false {
		t.Fatalf("overview: %v", overview)
	}
	send(23, 2, deviceLost, nil)
	want := []any{"4 reports in the last 7 days, more than any other new problem. 4 came in today.", "All are from NVIDIA graphics.",
		"Older builds sent 4 reports about this game and none about this problem."}
	if got := s.get("/overview", "fix_next", "reasons"); !reflect.DeepEqual(got, want) {
		t.Fatalf("reasons: %v", got)
	}
	detail := s.get(path).(map[string]any)
	var counts [][2]any
	for _, b := range detail["build_counts"].([]any) {
		counts = append(counts, [2]any{dig(t, b, "reports"), dig(t, b, "other_reports")})
	}
	if !reflect.DeepEqual(counts, [][2]any{{0.0, 2.0}, {0.0, 2.0}, {1.0, 0.0}, {3.0, 0.0}}) {
		t.Fatalf("build counts: %v", counts)
	}
	if !reflect.DeepEqual(detail["gpus"], []any{map[string]any{"name": "RTX 3080", "reports": 4.0}}) || dig(t, detail, "failure", "session") != "current" ||
		dig(t, detail, "builds", "count") != 2.0 || dig(t, detail, "three_hour_bars", 21, "reports") != 4.0 || dig(t, detail, "days", 13) != 4.0 {
		t.Fatalf("detail: %v", detail)
	}

	s.api("PATCH", path, `{"status":"investigating","note":"Reproduced"}`).want(200, "")
	if got := s.get("/overview", "fix_next", "problem", "kind"); got != "gpu_stopped" {
		t.Fatalf("fix next while someone is on the first: %v", got)
	}
	for query, want := range map[string]float64{"": 2, "?status=open": 2, "?status=new": 1, "?status=investigating": 1, "?gpu_vendor=AMD": 0,
		"?q=reproduced": 1, "?q=" + last: 1, "?program_id=" + program + "&sort=reports": 2, "?q=ocarina&sort=last_seen": 2} {
		if got := s.get("/problems"+query, "total"); got != want {
			t.Errorf("%s: %v problems, want %v", query, got, want)
		}
	}
	for _, query := range []string{"?sort=x", "?tz=Local", "?tz=../../etc/passwd", "?tz=Nowhere"} {
		s.api("GET", "/problems"+query, "").want(400, "invalid_request")
	}
	s.advance(3 * 24 * time.Hour)
	if s.get("/overview", "quiet") != true {
		t.Fatal("three silent days after 8 reports a day are not quiet")
	}
}

func TestTodayFollowsTheTimeZone(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	s.advance(8*time.Hour + 30*time.Minute) // 23:30 UTC, 00:30 on the 24th in Amsterdam
	id := s.submit(bundle(), set("state", "stuck"))
	s.advance(time.Hour) // 00:30 UTC, 01:30 in Amsterdam
	path := fmt.Sprintf("/problems/%v", s.get("/reports/"+id, "problem_id"))
	if got := s.get(path, "reports_today"); got != 0.0 {
		t.Fatalf("today in UTC: %v", got)
	}
	if got := s.get(path+"?tz=Europe/Amsterdam", "reports_today"); got != 1.0 {
		t.Fatalf("today in Amsterdam: %v", got)
	}
}

func TestFixedProblemsReopen(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	id := s.submit(failing(deviceLost), inBuild("build-731"))
	path := fmt.Sprintf("/problems/%v", s.get("/reports/"+id, "problem_id"))
	status := func() any { return s.get(path, "status") }
	for _, body := range []string{`{"fixed_in":"build-740"}`, `{"status":"new","fixed_in":"build-740"}`, `{"status":"fixed","fixed_in":"a b"}`, `{"title":""}`} {
		s.api("PATCH", path, body).want(400, "invalid_request")
	}
	s.api("PATCH", path, `{"status":"fixed","fixed_in":"build-740","title":"Lost device"}`).want(200, "")
	for _, tag := range []string{"build-739", "dev-0123456789", "nightly-aaaaaaaaaa"} {
		s.submit(failing(deviceLost), inBuild(tag))
		if status() != "fixed" {
			t.Fatalf("%s reopened a problem fixed in build-740", tag)
		}
	}
	s.advance(time.Hour)
	s.submit(failing(deviceLost), inBuild("build-740"))
	if got := s.get(path).(map[string]any); got["status"] != "new" || got["reopened_in"] != "build-740" || got["title"] != "Lost device" ||
		got["status_at"] != "2026-12-23T16:00:00Z" {
		t.Fatalf("reopened: %v", got)
	}
	s.api("PATCH", path, `{"status":"fixed","fixed_in":"nightly-0000000016"}`).want(200, "")
	older, olderZIP := nightly(21)
	s.submit(olderZIP(deviceLost), inBuild(older))
	if status() != "fixed" {
		t.Fatal("an older nightly reopened the problem")
	}
	tag, zip := nightly(30)
	s.submit(zip(deviceLost), inBuild(tag))
	if status() != "new" {
		t.Fatal("a newer nightly did not reopen the problem")
	}
	s.api("PATCH", path, `{"status":"ignored"}`).want(200, "")
	s.submit(zip(deviceLost), inBuild(tag))
	if status() != "ignored" {
		t.Fatal("an ignored problem came back")
	}
	if got := s.get("/builds", "builds", 0, "tag"); got != tag {
		t.Fatalf("newest build: %v", got)
	}
}

const namedLog = "[   0.100000] Frontend <Info> a/b.cpp:246:Log: Release: "

// earlier is a bundle whose previous session, from the named release, ended in a lost device.
func earlier(release string) []byte {
	return bundle(entry{previousLog, release + boot(program) + critical(deviceLost)}, entry{currentLog, boot(program)})
}

func (s *testServer) buildCounts(path string) map[string]float64 {
	s.t.Helper()
	counts := map[string]float64{"unknown": s.get(path, "builds", "unknown").(float64)}
	for _, b := range s.get(path, "build_counts").([]any) {
		if n := dig(s.t, b, "reports").(float64); n > 0 {
			counts[dig(s.t, b, "tag").(string)] = n
		}
	}
	return counts
}

func TestEarlierFailuresCountForTheirOwnBuild(t *testing.T) {
	const old = namedLog + "Lichii 2026.12.2 | build-731 | 4c0e80c1aa4c0e80c1aa4c0e80c1aa4c0e80c1aa\n"
	s := startServer(t, testConfig(t.TempDir()))
	id := s.submit(earlier(old), inBuild("build-740"))
	path := fmt.Sprintf("/problems/%v", s.get("/reports/"+id, "problem_id"))
	first := s.get(path, "builds", "first").(map[string]any)
	if first["tag"] != "build-731" || first["name"] != "Lichii 2026.12.2" || first["channel"] != "stable" || first["commit"] != "4c0e80c1aa4c0e80c1aa4c0e80c1aa4c0e80c1aa" {
		t.Fatalf("a build known only from a log: %v", first)
	}
	if got := s.get("/reports/"+id, "build", "tag"); got != "build-740" {
		t.Fatalf("the report's own build became %v", got)
	}
	s.api("PATCH", path, `{"status":"fixed","fixed_in":"build-740"}`).want(200, "")
	s.submit(earlier(old), inBuild("build-740"))
	s.submit(earlier(""), inBuild("build-740"))
	if got := s.get(path, "status"); got != "fixed" {
		t.Fatalf("a crash from before the update made it %v", got)
	}
	if got, want := s.buildCounts(path), map[string]float64{"build-731": 2, "unknown": 1}; !reflect.DeepEqual(got, want) {
		t.Fatalf("builds: %v, want %v", got, want)
	}
	s.submit(earlier(namedLog+"Lichii 2026.12.3 | build-740 | 0123456789\n"), inBuild("build-741"))
	if s.get(path, "status") != "new" || s.get(path, "reopened_in") != "build-740" {
		t.Fatalf("a crash in the build with the fix: %v", s.get(path))
	}
	s.advance(91 * 24 * time.Hour)
	last := s.submit(earlier(old), inBuild("build-741"))
	if err := s.sweep(t.Context()); err != nil {
		t.Fatal(err)
	}
	path = fmt.Sprintf("/problems/%v", s.get("/reports/"+last, "problem_id"))
	if got, want := s.buildCounts(path), map[string]float64{"build-731": 1, "unknown": 0}; !reflect.DeepEqual(got, want) {
		t.Fatalf("builds after the older reports expired: %v, want %v", got, want)
	}
}

func TestStartedInUsesTheBuildThatFailed(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	for _, day := range []int{20, 21} {
		tag, zip := nightly(day)
		for range 3 {
			s.submit(zip(""), inBuild(tag))
		}
	}
	const log = namedLog + "Nightly · 22 Dec 2026 · 01:00 UTC | nightly | 0000000016aaaaaaaaaaaaaaaaaaaaaaaaaaaaaa\n"
	newest, _ := nightly(23)
	id := s.submit(earlier(log), inBuild(newest))
	path := fmt.Sprintf("/problems/%v", s.get("/reports/"+id, "problem_id"))
	if got := s.get(path, "started_in", "build", "tag"); got != "nightly-0000000016" {
		t.Fatalf("started in %v", got)
	}
	s.submit(earlier(""), inBuild(newest))
	if got := s.get(path, "started_in"); got != nil {
		t.Fatalf("claimed a start although one report's build is unknown: %v", got)
	}
}

func TestUpgradeCorrectsStoredReports(t *testing.T) {
	const old = namedLog + "Lichii 2026.12.2 | build-731 | 4c0e80c1aa\n"
	c := testConfig(t.TempDir())
	s := startServer(t, c)
	id := s.submit(earlier(old), inBuild("build-740"))
	lost := s.submit(earlier(old), inBuild("build-740"))
	s.submit(failing(deviceLost), inBuild("build-740"))
	path := fmt.Sprintf("/problems/%v", s.get("/reports/"+id, "problem_id"))
	for _, query := range []string{
		"ALTER TABLE reports DROP COLUMN failed_build",
		"DELETE FROM builds WHERE tag='build-731'",
		"UPDATE reports SET reader_version=1, summary=json_set(summary, '$.previous_log.build', 'build-731') WHERE matched_by='previous_log'",
	} {
		if _, err := s.db.Exec(query); err != nil {
			t.Fatal(err)
		}
	}
	if err := os.Remove(s.zipPath(lost)); err != nil {
		t.Fatal(err)
	}
	s.stop()
	s = startServer(t, c)
	if got, want := s.buildCounts(path), map[string]float64{"build-740": 1, "unknown": 2}; !reflect.DeepEqual(got, want) {
		t.Fatalf("before the ZIPs are read again: %v, want %v", got, want)
	}
	s.readAll()
	if got, want := s.buildCounts(path), map[string]float64{"build-731": 1, "build-740": 1, "unknown": 1}; !reflect.DeepEqual(got, want) {
		t.Fatalf("after: %v, want %v", got, want)
	}
	s.stop()
	s = startServer(t, c)
	if got := s.buildCounts(path)["build-731"]; got != 1 {
		t.Fatalf("a second start changed it to %v", got)
	}
}

func TestOtherSitesCannotUseTheLogin(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	id := s.submit(bundle(), nil)
	for _, headers := range [][]string{{"Sec-Fetch-Site", "cross-site"}, {"Sec-Fetch-Site", "same-site"}, {"Origin", "https://evil.example"}} {
		a := do(t, "DELETE", s.dashboard.URL+"/api/v1/reports/"+id, nil, headers...)
		if a.status != http.StatusForbidden {
			t.Fatalf("%v: %d", headers, a.status)
		}
	}
	do(t, "DELETE", s.dashboard.URL+"/api/v1/reports/"+id, nil, "Sec-Fetch-Site", "same-origin").want(204, "")
	page := do(t, "GET", s.dashboard.URL+"/", nil)
	if page.status != 200 || page.header.Get("Content-Security-Policy") != pagePolicy || !bytes.Contains(page.raw, []byte("/js/app.js")) {
		t.Fatalf("page: %d %v", page.status, page.header)
	}
	s.api("GET", "/nope", "").want(404, "not_found")
}
