package main

import (
	"archive/zip"
	"bytes"
	"context"
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"reflect"
	"strings"
	"testing"
	"time"
)

func readData(t *testing.T, data []byte) (reading, error) {
	t.Helper()
	path := filepath.Join(t.TempDir(), "bundle.zip")
	if err := os.WriteFile(path, data, 0600); err != nil {
		t.Fatal(err)
	}
	file, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	return readInChild(t.Context(), file)
}

func rawZIP(t *testing.T, headers ...*zip.FileHeader) []byte {
	t.Helper()
	var out bytes.Buffer
	w := zip.NewWriter(&out)
	for _, h := range append([]*zip.FileHeader{{Name: "README.md"}}, headers...) {
		f, err := w.CreateHeader(h)
		if err != nil {
			t.Fatal(err)
		}
		if h.Name == "bundle.json" {
			_, _ = io.WriteString(f, `{"format":"lichii-bug-bundle"}`)
		}
	}
	if err := w.Close(); err != nil {
		t.Fatal(err)
	}
	return out.Bytes()
}

// patch changes the central directory record of one file, where a hostile client can lie.
func patch(t *testing.T, data []byte, name string, change func(record []byte)) []byte {
	t.Helper()
	data = bytes.Clone(data)
	for at := bytes.Index(data, []byte("PK\x01\x02")); at >= 0; {
		length := int(binary.LittleEndian.Uint16(data[at+28:]))
		if string(data[at+46:at+46+length]) == name {
			change(data[at:])
			return data
		}
		next := bytes.Index(data[at+4:], []byte("PK\x01\x02"))
		if next < 0 {
			break
		}
		at += 4 + next
	}
	t.Fatalf("%s is not in the ZIP", name)
	return nil
}

func TestHostileZIPsAreRejected(t *testing.T) {
	manifest := &zip.FileHeader{Name: "bundle.json"}
	link := &zip.FileHeader{Name: "link"}
	link.SetMode(os.ModeSymlink | 0777)
	device := &zip.FileHeader{Name: "device"}
	device.SetMode(os.ModeDevice | 0666)
	many := make([]*zip.FileHeader, 0, maxEntries+1)
	many = append(many, manifest)
	for i := range maxEntries {
		many = append(many, &zip.FileHeader{Name: fmt.Sprint(i)})
	}
	zeros := strings.Repeat("\x00", 1<<20)
	big := bundle(entry{"zeros", zeros})
	size := func(n uint32) func([]byte) {
		return func(record []byte) { binary.LittleEndian.PutUint32(record[24:], n) }
	}
	damaged := bundle(entry{"stored", string(randomBytes(5000))})
	damaged[bytes.Index(damaged, []byte("stored"))+2000] ^= 1
	for name, test := range map[string]struct {
		data []byte
		want string
	}{
		"not a ZIP":           {[]byte("hello"), "not a readable ZIP"},
		"empty":               {nil, "not a readable ZIP"},
		"cut off":             {bundle()[:100], "not a readable ZIP"},
		"parent path":         {bundle(entry{"../evil", ""}), "not plain"},
		"hidden parent":       {bundle(entry{"a/../../evil", ""}), "not plain"},
		"absolute path":       {bundle(entry{"/etc/passwd", ""}), "absolute"},
		"drive letter":        {bundle(entry{"C:evil", ""}), "drive letter"},
		"backslash":           {bundle(entry{`..\evil`, ""}), "backslash"},
		"double slash":        {bundle(entry{"a//b", ""}), "not plain"},
		"control character":   {bundle(entry{"a\nb", ""}), "control character"},
		"not UTF-8":           {bundle(entry{"a\xff", ""}), "not UTF-8"},
		"long name":           {bundle(entry{strings.Repeat("a", 513), ""}), "too long"},
		"duplicate":           {bundle(entry{"a", "1"}, entry{"a", "2"}), "same name twice"},
		"file and folder":     {bundle(entry{"a/", ""}, entry{"a", "2"}), "same name twice"},
		"symlink":             {rawZIP(t, manifest, link), "link or special"},
		"device":              {rawZIP(t, manifest, device), "link or special"},
		"too many files":      {rawZIP(t, many...), "more than 20000 files"},
		"no manifest":         {makeZIP(entry{"README.md", "x"}), "missing"},
		"no guide":            {makeZIP(entry{"bundle.json", "{}"}), "missing"},
		"manifest elsewhere":  {makeZIP(entry{"README.md", ""}, entry{"x/bundle.json", "{}"}), "missing"},
		"manifest not JSON":   {makeZIP(entry{"README.md", ""}, entry{"bundle.json", "{"}), "not valid JSON"},
		"manifest not ours":   {makeZIP(entry{"README.md", ""}, entry{"bundle.json", `{"format":"x"}`}), "not from Lichii"},
		"manifest too large":  {makeZIP(entry{"README.md", ""}, entry{"bundle.json", strings.Repeat(" ", 9<<20)}), "too large"},
		"encrypted":           {patch(t, big, "zeros", func(r []byte) { r[8] |= 1 }), "encrypted"},
		"unknown compression": {patch(t, big, "zeros", func(r []byte) { r[10] = 12 }), "compression"},
		"claims 3 GiB":        {patch(t, big, "zeros", size(3<<30)), "more than 2 GiB"},
		"holds more":          {patch(t, big, "zeros", size(1000)), "damaged file"},
		"holds less":          {patch(t, big, "zeros", size(2<<20)), "damaged file"},
		"wrong checksum":      {damaged, "damaged file"},
		"reaches past end":    {patch(t, big, "zeros", func(r []byte) { binary.LittleEndian.PutUint32(r[20:], 1<<30) }), "past the end"},
		"offset past end":     {patch(t, big, "zeros", func(r []byte) { binary.LittleEndian.PutUint32(r[42:], uint32(len(big)-40)) }), "damaged"},
	} {
		t.Run(name, func(t *testing.T) {
			got, err := readData(t, test.data)
			if err != nil || !strings.Contains(got.Rejected, test.want) {
				t.Fatalf("got %q %v, want %q", got.Rejected, err, test.want)
			}
		})
	}
}

// A directory this large needs more memory than the reader may use. The kernel ends the child, not the server.
func TestReaderMemoryLimit(t *testing.T) {
	if readerMemory > 256<<20 {
		t.Skip("the limit is raised for the race detector")
	}
	var out bytes.Buffer
	record := make([]byte, 46+1)
	copy(record, "PK\x01\x02")
	record[28] = 1
	record[46] = 'x'
	const count = 3_000_000
	for range count {
		out.Write(record)
	}
	end := make([]byte, 56+20+22)
	copy(end, "PK\x06\x06")
	binary.LittleEndian.PutUint64(end[4:], 44)
	binary.LittleEndian.PutUint64(end[24:], count)
	binary.LittleEndian.PutUint64(end[32:], count)
	binary.LittleEndian.PutUint64(end[40:], uint64(out.Len()))
	copy(end[56:], "PK\x06\x07")
	binary.LittleEndian.PutUint64(end[64:], uint64(out.Len()))
	binary.LittleEndian.PutUint32(end[72:], 1)
	copy(end[76:], "PK\x05\x06")
	for i := 84; i < 96; i++ {
		end[i] = 0xff
	}
	out.Write(end)
	got, err := readData(t, out.Bytes())
	if err == nil || !strings.Contains(err.Error(), "the reader stopped") {
		t.Fatalf("the reader was not stopped: %q %v", got.Rejected, err)
	}
}

func TestReaderIsGivenUpOn(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	captureLog(t)
	calls := 0
	s.readZIP = func(context.Context, *os.File) (reading, error) {
		calls++
		return reading{}, errors.New("killed")
	}
	id := s.submit(bundle(), nil)
	report := s.api("GET", "/reports/"+id, "").want(200, "").json()
	if calls != maxAttempts || report["state"] != "rejected" || report["zip"].(map[string]any)["reading"] != "failed" {
		t.Fatalf("after %d attempts: %v", calls, report)
	}
}

func TestReaderStopsAtItsTimeLimit(t *testing.T) {
	path := filepath.Join(t.TempDir(), "bundle.zip")
	if err := os.WriteFile(path, bundle(), 0600); err != nil {
		t.Fatal(err)
	}
	file, err := os.Open(path)
	if err != nil {
		t.Fatal(err)
	}
	defer file.Close()
	ctx, cancel := context.WithTimeout(t.Context(), time.Microsecond)
	defer cancel()
	if _, err := readInChild(ctx, file); err == nil {
		t.Fatal("the reader ignored its deadline")
	}
}

func TestRejectedReportKeepsItsSummary(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	captureLog(t)
	c := s.sender(bundle(entry{"../evil", "x"}))
	c.sendAll()
	s.readAll()
	if got := c.get().want(200, "").json(); !reflect.DeepEqual(got, map[string]any{"id": c.id, "state": "rejected"}) {
		t.Fatalf("answer to the app: %v", got)
	}
	c.complete().want(200, "")
	c.put(0).want(409, "already_complete")
	report := s.api("GET", "/reports/"+c.id, "").want(200, "").json()
	if report["description"] != "Sky turns white" || !strings.Contains(report["zip"].(map[string]any)["reject_reason"].(string), "unsafe name") {
		t.Fatalf("report: %v", report)
	}
	s.api("GET", "/reports/"+c.id+"/files/..%2Fevil", "").want(404, "not_found")
	if _, err := os.Stat(filepath.Join(s.dir, "evil")); err == nil {
		t.Fatal("a file escaped")
	}
	c.call("DELETE", "/v1/reports/"+c.id, nil).want(204, "")
}

const crashLine = `[ 412.338000] Common <Critical> src/common/windows/crash_handler.cpp:103:Report: Host crash: unhandled exception 0xc0000005 at ` +
	`lichii.exe+0x1c4e7a2 on thread 18244 "GPU", info 0x0 0x18; stack: lichii.exe+0x1c4e7a2 nvoglv64.dll+0x9f0`

func boot(program string) string {
	return "[   2.500000] Frontend <Info> lichii/main_window.cpp:3649:Boot: Booting game: " + program + " | Game | 1.0\n"
}

func critical(message string) string {
	return "[  60.000000] Render.Vulkan <Critical> video_core/x.cpp:20:Fail: " + message + "\n"
}

func TestReaderSummary(t *testing.T) {
	log := "[   0.100000] Frontend <Info> qt_common/qt_common.cpp:246:Log: Release: Nightly · 22 Dec 2026 · 20:42 UTC | nightly | 0d1788a\n" +
		boot("0400000000000001") + critical("GPU unresponsive: tick 1") + boot("0400486024DEC000") +
		"[   3.000000] HW.GPU <Warning> a/b.cpp:1:F: careful\n[   4.000000] HW.GPU <Error> a/b.cpp:1:F: \x1b[31mbad\u202e\n" +
		critical("Unimplemented format=1, which is harmless") + crashLine + "\r\n" + strings.Repeat("z", 200_000) + "\nlast"
	got, err := readData(t, bundle(
		entry{"logs/eden_log.txt", log}, entry{"folder/", ""},
		entry{"settings.txt", "[Renderer] a = 1\n[Renderer] b = 2 (global: 1)\n[Renderer] c = 3 (default: 3)\n[Core] d = x y (default: z)\n"},
		entry{"mods.json", `[{"name":"60 fps\u0007"}]`}, entry{"screenshot.png", pngImage(32, 18)}, entry{"frame/huge.png", pngImage(16385, 1)},
		entry{"frame/fake.jpg", "<script>alert(1)</script>"}, entry{"page.html", "<b>"}, entry{"threads/new-part.json", "{}"},
		entry{"trace/data.raw.zst", string(randomBytes(3000))}))
	if err != nil || got.Rejected != "" {
		t.Fatalf("%v %q", err, got.Rejected)
	}
	types := map[string]string{}
	for _, f := range got.Files {
		types[f.Path] = f.Type
	}
	if want := map[string]string{"bundle.json": typeText, "README.md": typeText, "logs/eden_log.txt": typeText, "settings.txt": typeText,
		"mods.json": typeText, "screenshot.png": typePNG, "frame/huge.png": typeBinary, "frame/fake.jpg": typeBinary, "page.html": typeBinary,
		"threads/new-part.json": typeText, "trace/data.raw.zst": typeBinary}; !reflect.DeepEqual(types, want) {
		t.Fatalf("types: %v", types)
	}
	d := got.Summary.Log
	if d.Game != "0400486024DEC000" || d.Lines != 10 || d.Warnings != 1 || d.Errors != 1 || d.Criticals != 3 ||
		*d.Release != (release{"Nightly · 22 Dec 2026 · 20:42 UTC", "nightly"}) {
		t.Fatalf("log: %+v", d)
	}
	b := d.Breakage
	if b == nil || b.Kind != "crash" || b.Title != "Crash at lichii.exe+0x1c4e7a2" || b.Thread != "GPU" || b.Number != 8 ||
		!reflect.DeepEqual(b.Frames, []frame{{"lichii.exe", "0x1c4e7a2"}, {"nvoglv64.dll", "0x9f0"}}) {
		t.Fatalf("failure: %+v", b)
	}
	if last := d.Last; last[len(last)-1] != "last" || len(last[len(last)-2]) > 2*keptLineRunes || strings.ContainsAny(strings.Join(last, ""), "\x1b\u202e") {
		t.Fatalf("last lines: %q", last)
	}
	raw, _ := json.Marshal(got.Summary.Settings)
	if string(raw) != `[{"category":"Renderer","name":"b","value":"2","global":"1","default":null},{"category":"Core","name":"d","value":"x y","global":null,"default":"z"}]` {
		t.Fatalf("settings: %s", raw)
	}
	if mods, _ := json.Marshal(got.Summary.Mods); string(mods) != `[{"name":"60 fps"}]` {
		t.Fatalf("mods: %s", mods)
	}
	if _, found := got.Summary.Bundle["parts"]; found || got.Summary.Bundle["format"] != bundleFormat {
		t.Fatalf("bundle: %v", got.Summary.Bundle)
	}
}

func TestHugeManifestIsBounded(t *testing.T) {
	var deep strings.Builder
	deep.WriteString(`{"format":"lichii-bug-bundle","deep":` + strings.Repeat("[", 5000) + strings.Repeat("]", 5000))
	for i := range 400 {
		fmt.Fprintf(&deep, `,"key%d":%q`, i, strings.Repeat("x", 9000))
	}
	deep.WriteString("}")
	got, err := readData(t, makeZIP(entry{"README.md", ""}, entry{"bundle.json", deep.String()}))
	if err != nil || got.Rejected != "" {
		t.Fatalf("%v %q", err, got.Rejected)
	}
	if raw, _ := json.Marshal(got.Summary); len(raw) > maxSummaryBytes {
		t.Fatalf("the summary has %d bytes", len(raw))
	}
}

func TestFailureLines(t *testing.T) {
	for line, want := range map[string]string{
		"Host crash: abort() on thread 7 \"\"; stack: a.dll+0x1":                    "crash|Crash: abort()",
		`Device loss occurred! First seen at C:\src\vk_scheduler.cpp:412 (f) on 1`:  "device_lost|Graphics driver lost the device in vk_scheduler.cpp",
		"GPU unresponsive: tick 7 not reached after 45 s":                           "gpu_stopped|The GPU stopped making progress",
		"The GPU driver ran out of host memory building a pipeline. Close programs": "out_of_memory|Graphics driver ran out of memory",
		"Emulated program broke execution! reason=0x00000000000001, info1=0x2":      "game_error|The game stopped itself with error 0x00000000000001",
		"/a/b/block.cpp: unreachable Can't commit":                                  "unreachable|Lichii gave up in block.cpp",
		"/a/b/block.cpp: assert x":                                                  "",
	} {
		got := ""
		if b := findBreakage(1, line, line); b != nil {
			got = b.Kind + "|" + b.Title
		}
		if got != want {
			t.Errorf("%s: got %q, want %q", line, got, want)
		}
	}
}

func TestClean(t *testing.T) {
	for in, want := range map[string]string{
		"a\r\nb\tc":                 "a\nb\tc",
		"\x1b[31mred\x00\x7f\u009b": "[31mred",
		"\u202eevil\u2066\ufeff":    "evil",
		"tag\U000e0041":             "tag",
		"👨‍👩‍👧 می‌خواهم":            "👨‍👩‍👧 می‌خواهم",
		"bad\xff":                   "bad�",
	} {
		if got := clean(in, 100); got != want {
			t.Errorf("%q: got %q, want %q", in, got, want)
		}
	}
	if got := clean("12345", 4); got != "1234…" {
		t.Errorf("a long text became %q", got)
	}
}
