package main

import (
	"bufio"
	"bytes"
	"encoding/hex"
	"fmt"
	"io"
	"io/fs"
	"net"
	"net/http"
	"net/netip"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"sync"
	"testing"
	"time"
)

func TestUploadFollowsTheContract(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	status := do(t, "GET", s.upload.URL+"/v1/status", nil).want(200, "").json()
	if want := map[string]any{"accepting": true, "max_bytes": float64(1 << 20), "part_bytes": 1000.0, "message": ""}; !reflect.DeepEqual(status, want) {
		t.Fatalf("status: %v", status)
	}
	c := s.sender(randomBytes(2500))
	created := c.create().want(201, "").json()
	want := map[string]any{"id": c.id, "state": "uploading", "part_bytes": 1000.0, "part_count": 3.0, "received_parts": []any{},
		"upload_expires_at": "2026-12-30T15:00:00Z"}
	if !reflect.DeepEqual(created, want) {
		t.Fatalf("created: %v", created)
	}
	if len(c.id) != 12 || strings.ContainsAny(c.id[3:], "ILOU") {
		t.Fatalf("report ID: %s", c.id)
	}
	if again := c.create().want(200, "").json(); !reflect.DeepEqual(again, want) {
		t.Fatalf("repeated create: %v", again)
	}
	c.put(2).want(204, "")
	c.put(0).want(204, "")
	c.put(0).want(204, "")
	if got := c.get().want(200, "").json()["received_parts"]; !reflect.DeepEqual(got, []any{0.0, 2.0}) {
		t.Fatalf("received parts: %v", got)
	}
	if missing := c.complete().want(409, "parts_missing").detail("missing_parts"); !reflect.DeepEqual(missing, []any{1.0}) {
		t.Fatalf("missing parts: %v", missing)
	}
	c.put(1).want(204, "")
	done := map[string]any{"id": c.id, "state": "received", "delete_after": "2027-03-23T15:00:00Z"}
	for _, call := range []func() answer{c.complete, c.complete, c.get, c.create} {
		if got := call().want(200, "").json(); !reflect.DeepEqual(got, done) {
			t.Fatalf("after completion: %v", got)
		}
	}
	c.put(1).want(409, "already_complete")
	stored, err := os.ReadFile(s.zipPath(c.id))
	if err != nil || !bytes.Equal(stored, c.data) {
		t.Fatalf("stored file differs: %v", err)
	}
	c.call("DELETE", "/v1/reports/"+c.id, nil).want(204, "")
	c.get().want(404, "not_found")
	c.call("DELETE", "/v1/reports/"+c.id, nil).want(404, "not_found")
	if !gone(s.zipPath(c.id)) {
		t.Fatal("the deleted report's file is still there")
	}
}

func TestDeleteWhileUploading(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c := s.sender(randomBytes(1500))
	c.create().want(201, "")
	c.put(0).want(204, "")
	c.call("DELETE", "/v1/reports/"+c.id, nil).want(204, "")
	c.put(1).want(404, "not_found")
	c.complete().want(404, "not_found")
	if !gone(s.zipPath(c.id)) {
		t.Fatal("the cancelled upload's file is still there")
	}
}

func TestCreateChecksEveryField(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	long := strings.Repeat("é", 201)
	set := func(section, name string, value any) func(map[string]any) {
		return func(body map[string]any) {
			if section != "" {
				body = body[section].(map[string]any)
			}
			body[name] = value
		}
	}
	for name, change := range map[string]func(map[string]any){
		"schema":              set("", "schema", 2),
		"kind":                set("", "kind", "crash"),
		"created_at":          set("", "created_at", "yesterday"),
		"no build":            set("", "build", nil),
		"channel":             set("build", "channel", "beta"),
		"long tag":            set("build", "tag", long),
		"os":                  set("platform", "os", "beos"),
		"arch":                set("platform", "arch", ""),
		"description":         set("", "description", strings.Repeat("é", 4001)),
		"description type":    set("", "description", 5),
		"lower-case program":  set("game", "program_id", "0400486024dec000"),
		"long title":          set("game", "title", long),
		"long gpu":            set("gpu", "name", long),
		"state":               set("", "state", "sleeping"),
		"file format":         set("file", "format", "zip"),
		"file format version": set("file", "format_version", 0),
		"file bytes":          set("file", "bytes", 0),
		"file hash":           set("file", "sha256", strings.Repeat("A", 64)),
		"too large body":      set("", "filler", strings.Repeat("x", 65<<10)),
	} {
		t.Run(name, func(t *testing.T) {
			c := s.sender([]byte("data"))
			change(c.body)
			c.create().want(400, "invalid_request")
		})
	}
	c := s.sender([]byte("data"))
	c.body["description"], c.body["game"], c.body["gpu"] = strings.Repeat("é", 4000), nil, nil
	delete(c.body, "state")
	c.create().want(201, "")
	c = s.sender(nil)
	c.body["file"] = map[string]any{"format": bundleFormat, "format_version": 1, "bytes": 1<<20 + 1, "sha256": digestOf(nil)}
	if got := c.create().want(413, "too_large").detail("max_bytes"); got != float64(1<<20) {
		t.Fatalf("max_bytes: %v", got)
	}
}

func TestKeys(t *testing.T) {
	dir := t.TempDir()
	s := startServer(t, testConfig(dir))
	c := s.sender(randomBytes(1500))
	c.create().want(201, "")
	c.put(0).want(204, "")
	calls := func(id string) map[string][2]string {
		return map[string][2]string{"get": {"GET", "/v1/reports/" + id}, "part": {"PUT", "/v1/reports/" + id + "/parts/1"},
			"complete": {"POST", "/v1/reports/" + id + "/complete"}, "delete": {"DELETE", "/v1/reports/" + id}}
	}
	other := s.sender(nil)
	for name, call := range calls(c.id) {
		wrong := other.call(call[0], call[1], nil).want(404, "not_found")
		unknown := calls("LR-0000-0000")[name]
		if got := other.call(unknown[0], unknown[1], nil).want(404, "not_found"); !bytes.Equal(got.raw, wrong.raw) {
			t.Errorf("%s tells a wrong key from an unknown report", name)
		}
	}
	for _, header := range []string{"", "Bearer short", "Bearer " + c.key + "x", "Basic " + c.key} {
		for _, call := range append([][2]string{{"POST", "/v1/reports"}}, calls(c.id)["get"], calls(c.id)["part"]) {
			do(t, call[0], s.upload.URL+call[1], nil, "Authorization", header).want(401, "key_required")
		}
	}
	reused := s.sender(randomBytes(20))
	reused.key = c.key
	reused.create().want(409, "key_reused")
	if got := c.get().want(200, "").json()["received_parts"]; !reflect.DeepEqual(got, []any{0.0}) {
		t.Fatalf("a stranger changed the upload: %v", got)
	}
	s.stop()
	if found := searchFiles(t, dir, c.key); found != "" {
		t.Fatalf("the key itself is in %s", found)
	}
}

func searchFiles(t *testing.T, dir string, needles ...string) string {
	t.Helper()
	found := ""
	err := filepath.WalkDir(dir, func(path string, d fs.DirEntry, err error) error {
		if err != nil || d.IsDir() {
			return err
		}
		raw, err := os.ReadFile(path)
		for _, needle := range needles {
			if strings.Contains(path, needle) || bytes.Contains(raw, []byte(needle)) {
				found = path
			}
		}
		return err
	})
	if err != nil {
		t.Fatal(err)
	}
	return found
}

func TestPartChecks(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c := s.sender(randomBytes(2500))
	c.create().want(201, "")
	c.put(0).want(204, "")
	full := c.part(0)
	c.putBody(0, bytes.NewReader(full), digestOf(c.part(1))).want(422, "part_mismatch")
	c.putBody(0, bytes.NewReader(full[:999]), digestOf(full[:999])).want(422, "part_mismatch")
	c.putBody(2, bytes.NewReader(full), digestOf(full)).want(422, "part_mismatch")
	c.putBody(1, bytes.NewReader(full), "").want(422, "part_mismatch")
	c.putBody(3, bytes.NewReader(full), digestOf(full)).want(400, "invalid_request")
	c.putBody(1, bytes.NewReader(make([]byte, 9<<20)), digestOf(full)).want(422, "part_mismatch")
	if got := c.get().json()["received_parts"]; !reflect.DeepEqual(got, []any{0.0}) {
		t.Fatalf("a refused part changed what is stored: %v", got)
	}
	// Bodies without Content-Length, as Cloudflare may send them.
	chunked := func(data []byte) io.Reader { return io.MultiReader(bytes.NewReader(data)) }
	c.putBody(1, chunked(c.data[1000:2001]), digestOf(c.part(1))).want(422, "part_mismatch")
	c.putBody(1, chunked(c.data[1000:1999]), digestOf(c.part(1))).want(422, "part_mismatch")
	c.putBody(1, chunked(c.part(1)), digestOf(c.part(1))).want(204, "")
	c.putBody(2, chunked(c.part(2)), digestOf(c.part(2))).want(204, "")
	c.complete().want(200, "")
}

func TestBrokenConnectionsAndRestart(t *testing.T) {
	c := testConfig(t.TempDir())
	s := startServer(t, c)
	app := s.sender(randomBytes(3500))
	app.create().want(201, "")
	app.put(0).want(204, "")
	for _, resend := range []int{0, 1} {
		conn, err := net.Dial("tcp", s.upload.Listener.Addr().String())
		if err != nil {
			t.Fatal(err)
		}
		fmt.Fprintf(conn, "PUT /v1/reports/%s/parts/%d HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\nContent-Length: 1000\r\nX-Part-SHA256: %s\r\n\r\n",
			app.id, resend, app.key, digestOf(app.part(resend)))
		if _, err := conn.Write(app.part(resend)[:600]); err != nil {
			t.Fatal(err)
		}
		conn.Close()
	}
	if got := app.get().want(200, "").json()["received_parts"]; !reflect.DeepEqual(got, []any{0.0}) {
		t.Fatalf("half a part counted: %v", got)
	}
	s.stop()

	s = startServer(t, c)
	app.testServer = s
	if got := app.get().want(200, "").json()["received_parts"]; !reflect.DeepEqual(got, []any{0.0}) {
		t.Fatalf("parts lost in a restart: %v", got)
	}
	for n := 1; n < app.parts(); n++ {
		app.put(n).want(204, "")
	}
	app.complete().want(200, "")
	s.stop()

	s = startServer(t, c)
	app.testServer = s
	if got := app.complete().want(200, "").json()["state"]; got != "received" {
		t.Fatalf("state after a restart: %v", got)
	}
}

func TestRefusedPartIsReadBeforeTheAnswer(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	conn, err := net.Dial("tcp", s.upload.Listener.Addr().String())
	if err != nil {
		t.Fatal(err)
	}
	defer conn.Close()
	body := make([]byte, partBytes)
	fmt.Fprintf(conn, "PUT /v1/reports/LR-0000-0000/parts/0 HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer %s\r\nContent-Length: %d\r\n\r\n", newKey(), len(body))
	if _, err := conn.Write(body); err != nil {
		t.Fatalf("the server hung up on a client that was still sending: %v", err)
	}
	res, err := http.ReadResponse(bufio.NewReader(conn), nil)
	if err != nil || res.StatusCode != 404 {
		t.Fatalf("answer: %v %v", res, err)
	}
}

func TestWrongFileHashDropsEveryPart(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	right := randomBytes(2500)
	c := s.sender(right)
	c.create().want(201, "")
	c.data = append(bytes.Clone(right[:1500]), randomBytes(1000)...)
	for n := range c.parts() {
		c.put(n).want(204, "")
	}
	c.complete().want(422, "file_mismatch")
	if got := c.get().want(200, "").json()["received_parts"]; !reflect.DeepEqual(got, []any{}) {
		t.Fatalf("parts left after a mismatch: %v", got)
	}
	c.data = right
	for n := range c.parts() {
		c.put(n).want(204, "")
	}
	c.complete().want(200, "")
}

func TestReplacedPart(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c := s.sender(randomBytes(1000))
	c.create().want(201, "")
	other := randomBytes(1000)
	c.putBody(0, bytes.NewReader(other), digestOf(other)).want(204, "")
	c.put(0).want(204, "")
	c.complete().want(200, "")
}

func TestSamePartTwiceAtOnce(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	c := s.sender(randomBytes(5000))
	c.create().want(201, "")
	var group sync.WaitGroup
	for n := range c.parts() {
		for range 2 {
			group.Go(func() {
				for c.put(n).status == 429 {
					time.Sleep(time.Millisecond)
				}
			})
		}
	}
	group.Wait()
	c.complete().want(200, "")
}

func TestAddressLimits(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	from := func(address string) *sender {
		c := s.sender(randomBytes(10))
		c.address = address
		return c
	}
	var open []*sender
	for i := range 3 {
		c := from(fmt.Sprintf("2001:db8:1:2::%x", i))
		c.create().want(201, "")
		open = append(open, c)
	}
	if a := from("2001:db8:1:2:ffff::1").create().want(429, "rate_limited"); a.header.Get("Retry-After") == "" {
		t.Fatal("no Retry-After")
	}
	from("2001:db8:1:3::1").create().want(201, "")
	open[0].create().want(200, "")
	open[0].call("DELETE", "/v1/reports/"+open[0].id, nil).want(204, "")
	from("2001:db8:1:2::9").create().want(201, "")

	made := 0
	for hour := range 4 {
		for {
			c := from("::ffff:198.51.100.7")
			a := c.create()
			if a.status == 429 {
				break
			}
			a.want(201, "")
			c.call("DELETE", "/v1/reports/"+c.id, nil).want(204, "")
			made++
		}
		if want := min(30, (hour+1)*10); made != want {
			t.Fatalf("%d reports after %d hours, want %d", made, hour+1, want)
		}
		from("198.51.100.7").create().want(429, "rate_limited")
		s.advance(time.Hour)
	}
	s.advance(21 * time.Hour)
	from("198.51.100.7").create().want(201, "")
}

func TestWholeServerLimits(t *testing.T) {
	c := testConfig(t.TempDir())
	c.dailyBytes = 5000
	s := startServer(t, c)
	var open []*sender
	for range maxUnfinished {
		app := s.sender(randomBytes(1500))
		app.create().want(201, "")
		open = append(open, app)
	}
	if a := s.sender(randomBytes(10)).create().want(503, "not_accepting"); a.header.Get("Retry-After") == "" {
		t.Fatal("no Retry-After")
	}
	for _, app := range open[:5] {
		app.put(0).want(204, "")
	}
	if a := open[5].put(0).want(503, "not_accepting"); a.header.Get("Retry-After") != "32400" {
		t.Fatalf("Retry-After: %s", a.header.Get("Retry-After"))
	}
	if do(t, "GET", s.upload.URL+"/v1/status", nil).json()["accepting"] != false {
		t.Fatal("still accepting without a budget")
	}
	s.advance(9 * time.Hour)
	open[5].put(0).want(204, "")
}

func TestSilentUploadsMakePlace(t *testing.T) {
	c := testConfig(t.TempDir())
	c.dailyBytes = 5000
	s := startServer(t, c)
	var open []*sender
	for range maxUnfinished {
		app := s.sender(randomBytes(1500))
		app.create().want(201, "")
		open = append(open, app)
		s.advance(time.Second)
	}
	open[1].put(0).want(204, "")
	s.advance(50 * time.Minute)
	open[0].put(0).want(204, "")
	s.sender(randomBytes(10)).create().want(503, "not_accepting")

	// open[1] sent its part after everyone else was created, so open[2] has been silent the longest.
	s.advance(10 * time.Minute)
	s.sender(randomBytes(6000)).create().want(503, "not_accepting")
	open[2].get().want(200, "")
	s.sender(randomBytes(10)).create().want(201, "")
	open[2].get().want(404, "not_found")
	open[2].put(0).want(404, "not_found")
	for _, app := range []*sender{open[0], open[1], open[3]} {
		app.get().want(200, "")
	}

	// The app that lost its place creates the report again with a new key and takes the next one.
	open[2].key = newKey()
	open[2].create().want(201, "")
	open[3].get().want(404, "not_found")
	open[2].put(0).want(204, "")
	open[2].put(1).want(204, "")
	open[2].complete().want(200, "")

	// open[1] has now been silent for exactly an hour, which is not yet enough. A finished report never makes place, and a dropped upload's bytes are gone from the disk.
	for n := 4; n < maxUnfinished; n++ {
		s.sender(randomBytes(10)).create().want(201, "")
	}
	if gone(s.zipPath(open[1].id)) {
		t.Fatal("dropped an upload while others were silent longer")
	}
	s.sender(randomBytes(10)).create().want(201, "")
	s.sender(randomBytes(10)).create().want(503, "not_accepting")
	s.advance(time.Second)
	s.sender(randomBytes(10)).create().want(201, "")
	open[1].get().want(404, "not_found")
	if !gone(s.zipPath(open[1].id)) {
		t.Fatal("the dropped upload's parts are still on the disk")
	}
	s.sender(randomBytes(10)).create().want(503, "not_accepting")
	open[0].get().want(200, "")
	open[2].get().want(200, "")
}

func TestPaused(t *testing.T) {
	c := testConfig(t.TempDir())
	s := startServer(t, c)
	app := s.sender(randomBytes(10))
	app.create().want(201, "")
	s.stop()
	c.paused, c.message = true, "Back tomorrow"
	s = startServer(t, c)
	app.testServer = s
	status := do(t, "GET", s.upload.URL+"/v1/status", nil).want(200, "").json()
	if status["accepting"] != false || status["message"] != "Back tomorrow" {
		t.Fatalf("status: %v", status)
	}
	s.sender(randomBytes(10)).create().want(503, "not_accepting")
	app.create().want(200, "")
	app.put(0).want(204, "")
	app.complete().want(200, "")
}

func (s *testServer) setStoreRoom(room int64) {
	s.t.Helper()
	u, err := s.usage(s.t.Context())
	if err != nil {
		s.t.Fatal(err)
	}
	s.storeBytes = u.total() + room
}

func TestFullStorageDropsTheOldestUnpinnedZIPs(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	const size = 300_000
	s.partBytes = size
	var ids []string
	for range 3 {
		ids = append(ids, s.submit(bundle(entry{"frame/data.bin", string(randomBytes(size - 2000))}), nil))
		s.advance(time.Minute)
	}
	s.api("PATCH", "/reports/"+ids[0], `{"pinned":true}`).want(200, "")
	s.setStoreRoom(size / 2)

	app := s.sender(randomBytes(size))
	app.create().want(201, "")
	for _, id := range ids {
		if gone(s.zipPath(id)) {
			t.Fatal("an upload that has not arrived pushed out a report")
		}
	}
	app.put(0).want(204, "")
	if gone(s.zipPath(ids[0])) || !gone(s.zipPath(ids[1])) || gone(s.zipPath(ids[2])) {
		t.Fatal("the wrong ZIP was deleted")
	}
	kept := s.api("GET", "/reports/"+ids[1], "").want(200, "").json()
	if zip := kept["zip"].(map[string]any); kept["description"] != "Sky turns white" || zip["stored"] != false || zip["removed"] != "storage" ||
		kept["summary"].(map[string]any)["bundle"] == nil {
		t.Fatalf("the summary did not survive: %v", kept)
	}
	s.api("GET", "/reports/"+ids[1]+"/zip", "").want(404, "not_found")
	app.complete().want(200, "")

	s.api("PATCH", "/reports/"+ids[2], `{"pinned":true}`).want(200, "")
	s.api("PATCH", "/reports/"+app.id, `{"pinned":true}`).want(200, "")
	s.setStoreRoom(size / 2)
	if a := s.sender(randomBytes(size)).create().want(503, "storage_full"); a.header.Get("Retry-After") == "" {
		t.Fatal("no Retry-After")
	}
	s.setStoreRoom(size + 100_000)
	late := s.sender(randomBytes(size))
	late.create().want(201, "")
	s.setStoreRoom(size / 2)
	late.put(0).want(503, "storage_full")
	if got := late.get().want(200, "").json()["received_parts"]; !reflect.DeepEqual(got, []any{}) {
		t.Fatalf("a refused part counted: %v", got)
	}
}

func TestLowDiskRefusesWithoutDeleting(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	id := s.submit(bundle(), nil)
	open := s.sender(randomBytes(100))
	open.create().want(201, "")
	s.disk = s.minFree + 50
	open.put(0).want(503, "storage_full")
	s.sender(randomBytes(100)).create().want(503, "storage_full")
	if do(t, "GET", s.upload.URL+"/v1/status", nil).json()["accepting"] != false {
		t.Fatal("still accepting with a full disk")
	}
	if gone(s.zipPath(id)) {
		t.Fatal("a report was deleted because something else filled the disk")
	}
}

func TestExpiry(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	done := s.submit(bundle(), nil)
	s.api("PATCH", "/reports/"+done, `{"pinned":true}`).want(200, "")
	c := s.sender(randomBytes(1500))
	c.create().want(201, "")
	s.advance(6 * 24 * time.Hour)
	c.put(0).want(204, "")
	s.advance(6 * 24 * time.Hour)
	if got := c.get().want(200, "").json()["upload_expires_at"]; got != "2027-01-05T15:00:00Z" {
		t.Fatalf("expiry was not moved by the last part: %v", got)
	}
	s.advance(24 * time.Hour)
	c.get().want(404, "not_found")
	c.put(1).want(404, "not_found")
	old := c.id
	c.create().want(201, "")
	if c.id == old || !gone(s.zipPath(old)) {
		t.Fatal("an expired upload was reused")
	}
	if err := s.sweep(t.Context()); err != nil {
		t.Fatal(err)
	}
	s.api("GET", "/reports/"+done, "").want(200, "")
	s.advance(80 * 24 * time.Hour)
	if err := s.sweep(t.Context()); err != nil {
		t.Fatal(err)
	}
	s.api("GET", "/reports/"+done, "").want(404, "not_found")
	if left, _ := os.ReadDir(filepath.Join(s.dir, "zips")); len(left) != 0 {
		t.Fatalf("files left after expiry: %v", left)
	}
}

func TestAddressesStayOutOfFilesAndLogs(t *testing.T) {
	out := captureLog(t)
	dir := t.TempDir()
	s := startServer(t, testConfig(dir))
	v4, v6 := netip.MustParseAddr("198.51.100.77"), netip.MustParseAddr("2001:db8:aa:bb:cc:dd:ee:ff")
	for _, address := range []netip.Addr{v4, v6} {
		c := s.sender(bundle())
		c.address = address.String()
		c.sendAll()
		c.putBody(0, strings.NewReader("x"), "bad").want(409, "already_complete")
		for range 4 {
			extra := s.sender(randomBytes(10))
			extra.address = c.address
			extra.create()
		}
	}
	s.readAll()
	broken := guard("", http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) { panic(r.Header.Get("CF-Connecting-IP")) }))
	func() {
		defer func() { _ = recover() }()
		r, _ := http.NewRequest("GET", "/", nil)
		r.Header.Set("CF-Connecting-IP", v4.String())
		broken.ServeHTTP(&discardResponse{}, r)
	}()
	s.db.Close()
	if _, err := s.usage(t.Context()); err == nil {
		t.Fatal("expected the closed database to fail")
	}
	c := s.sender(nil)
	c.address = v4.String()
	c.id = "LR-0000-0000"
	c.get().want(500, "internal_error")
	s.stop()
	var needles []string
	for _, address := range []netip.Addr{v4, v6} {
		raw := address.AsSlice()
		needles = append(needles, address.String(), address.StringExpanded(), string(raw), hex.EncodeToString(raw), "127.0.0.1")
	}
	if found := searchFiles(t, dir, needles...); found != "" {
		t.Fatalf("an address is in %s", found)
	}
	text := out.String()
	if !strings.Contains(text, "panic in a request handler: string") || !strings.Contains(text, "request failed") {
		t.Fatalf("the failures were not logged:\n%s", text)
	}
	for _, needle := range needles {
		if strings.Contains(text, needle) {
			t.Fatalf("%q is in the log:\n%s", needle, text)
		}
	}
}

type discardResponse struct{ header http.Header }

func (d *discardResponse) Header() http.Header {
	if d.header == nil {
		d.header = http.Header{}
	}
	return d.header
}
func (*discardResponse) Write(p []byte) (int, error) { return len(p), nil }
func (*discardResponse) WriteHeader(int)             {}

func TestAutomaticReportsAreNotAcceptedYet(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	s.sender(nil).call("POST", "/v1/auto-reports", strings.NewReader("{}")).want(404, "not_found")
	s.sender(nil).call("GET", "/api/v1/reports", nil).want(404, "not_found")
}
