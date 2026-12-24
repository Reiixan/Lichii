package main

import (
	"archive/zip"
	"bytes"
	"context"
	"crypto/rand"
	"crypto/sha256"
	"encoding/base64"
	"encoding/hex"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	"image/png"
	"io"
	"log"
	"net/http"
	"net/http/httptest"
	"os"
	"strings"
	"sync"
	"testing"
	"time"
)

// The reader runs this test binary as its child process, like the server does with its own.
func TestMain(m *testing.M) {
	if len(os.Args) == 2 && os.Args[1] == "read-zip" {
		if err := readZIPCommand(); err != nil {
			os.Exit(1)
		}
		os.Exit(0)
	}
	os.Exit(m.Run())
}

type testServer struct {
	*server
	t         *testing.T
	upload    *httptest.Server
	dashboard *httptest.Server
	clockMu   sync.Mutex
	clock     time.Time
	disk      int64
}

func (s *testServer) advance(d time.Duration) {
	s.clockMu.Lock()
	defer s.clockMu.Unlock()
	s.clock = s.clock.Add(d)
}

func testConfig(dir string) config {
	return config{dir: dir, maxBytes: 1 << 20, partBytes: 1000, storeBytes: 1 << 30, dailyBytes: 1 << 30, minFree: 1 << 20,
		retention: 90 * 24 * time.Hour, localLogin: true}
}

func startServer(t *testing.T, c config) *testServer {
	t.Helper()
	inner, err := openServer(c)
	if err != nil {
		t.Fatal(err)
	}
	s := &testServer{server: inner, t: t, clock: time.Date(2026, 12, 23, 15, 0, 0, 0, time.UTC), disk: 1 << 40}
	inner.now = func() time.Time {
		s.clockMu.Lock()
		defer s.clockMu.Unlock()
		return s.clock
	}
	inner.free = func() (int64, error) { return s.disk, nil }
	s.upload = httptest.NewUnstartedServer(nil)
	s.upload.Config = newHTTPServer(inner.uploadHandler())
	s.upload.Start()
	s.dashboard = httptest.NewUnstartedServer(nil)
	s.dashboard.Config = newHTTPServer(inner.dashboardHandler())
	s.dashboard.Start()
	t.Cleanup(s.stop)
	return s
}

func (s *testServer) stop() {
	s.upload.Close()
	s.dashboard.Close()
	s.db.Close()
}

type answer struct {
	t      *testing.T
	status int
	header http.Header
	raw    []byte
}

func (a answer) json() map[string]any {
	a.t.Helper()
	var value map[string]any
	if err := json.Unmarshal(a.raw, &value); err != nil {
		a.t.Fatalf("not JSON: %q", a.raw)
	}
	return value
}

func (a answer) want(status int, code string) answer {
	a.t.Helper()
	got := ""
	if a.status >= 400 {
		got, _ = a.json()["error"].(map[string]any)["code"].(string)
	}
	if a.status != status || got != code {
		a.t.Fatalf("got %d %q, want %d %q: %s", a.status, got, status, code, a.raw)
	}
	return a
}

func (a answer) detail(name string) any {
	a.t.Helper()
	return a.json()["error"].(map[string]any)[name]
}

func do(t *testing.T, method, url string, body io.Reader, headers ...string) answer {
	t.Helper()
	r, err := http.NewRequest(method, url, body)
	if err != nil {
		t.Fatal(err)
	}
	for i := 0; i < len(headers); i += 2 {
		r.Header.Set(headers[i], headers[i+1])
	}
	res, err := http.DefaultTransport.RoundTrip(r)
	if err != nil {
		t.Fatal(err)
	}
	defer res.Body.Close()
	raw, err := io.ReadAll(res.Body)
	if err != nil {
		t.Fatal(err)
	}
	return answer{t, res.StatusCode, res.Header, raw}
}

// sender plays the app: one key, one ZIP.
type sender struct {
	*testServer
	key, id string
	data    []byte
	address string
	body    map[string]any
}

func digestOf(data []byte) string {
	sum := sha256.Sum256(data)
	return hex.EncodeToString(sum[:])
}

func newKey() string {
	var raw [32]byte
	_, _ = rand.Read(raw[:])
	return base64.RawURLEncoding.EncodeToString(raw[:])
}

func (s *testServer) sender(data []byte) *sender {
	var body map[string]any
	if err := json.Unmarshal([]byte(`{"schema":1,"kind":"manual","created_at":"2026-12-23T15:04:05Z","description":"Sky turns white",
	    "build":{"tag":"build-731","commit":"0d1788a","channel":"stable"},
	    "platform":{"os":"windows","os_version":"Windows 11 26H2","arch":"x86_64"},
	    "game":{"program_id":"0400486024DEC000","version":"1.0.1","title":"Ocarina of Time","switch2":true},
	    "gpu":{"name":"RTX 3080","driver":"580.1","api":"1.4.303"},"state":"running","unknown":[1]}`), &body); err != nil {
		s.t.Fatal(err)
	}
	body["file"] = map[string]any{"format": bundleFormat, "format_version": 1, "bytes": len(data), "sha256": digestOf(data)}
	var address [2]byte
	_, _ = rand.Read(address[:])
	return &sender{testServer: s, key: newKey(), data: data, body: body, address: fmt.Sprintf("203.0.%d.%d", address[0], address[1])}
}

func (c *sender) call(method, path string, body io.Reader, headers ...string) answer {
	c.t.Helper()
	return do(c.t, method, c.upload.URL+path, body, append([]string{"Authorization", "Bearer " + c.key, "CF-Connecting-IP", c.address}, headers...)...)
}

func (c *sender) create() answer {
	c.t.Helper()
	raw, err := json.Marshal(c.body)
	if err != nil {
		c.t.Fatal(err)
	}
	a := c.call("POST", "/v1/reports", bytes.NewReader(raw), "Content-Type", "application/json")
	if a.status < 300 {
		c.id = a.json()["id"].(string)
	}
	return a
}

func (c *sender) part(n int) []byte {
	size := int(c.partBytes)
	return c.data[n*size : min(len(c.data), (n+1)*size)]
}

func (c *sender) parts() int { return (len(c.data) + int(c.partBytes) - 1) / int(c.partBytes) }

func (c *sender) put(n int) answer {
	c.t.Helper()
	return c.putBody(n, bytes.NewReader(c.part(n)), digestOf(c.part(n)))
}

func (c *sender) putBody(n int, body io.Reader, digest string) answer {
	c.t.Helper()
	return c.call("PUT", fmt.Sprintf("/v1/reports/%s/parts/%d", c.id, n), body, "X-Part-SHA256", digest)
}

func (c *sender) complete() answer {
	c.t.Helper()
	return c.call("POST", "/v1/reports/"+c.id+"/complete", nil)
}

func (c *sender) get() answer {
	c.t.Helper()
	return c.call("GET", "/v1/reports/"+c.id, nil)
}

func (c *sender) sendAll() {
	c.t.Helper()
	c.create().want(201, "")
	for n := range c.parts() {
		c.put(n).want(204, "")
	}
	c.complete().want(200, "")
}

// submit uploads a ZIP and lets the reader handle it.
func (s *testServer) submit(data []byte, change func(map[string]any)) string {
	s.t.Helper()
	c := s.sender(data)
	if change != nil {
		change(c.body)
	}
	c.sendAll()
	s.readAll()
	return c.id
}

func (s *testServer) readAll() {
	s.t.Helper()
	for {
		busy, err := s.readNext(context.Background())
		if err != nil {
			s.t.Fatal(err)
		}
		if !busy {
			return
		}
	}
}

func (s *testServer) api(method, path, body string) answer {
	s.t.Helper()
	return do(s.t, method, s.dashboard.URL+"/api/v1"+path, strings.NewReader(body), "Content-Type", "application/json")
}

type entry struct {
	name string
	data string
}

func bundle(extra ...entry) []byte {
	return makeZIP(append([]entry{{"bundle.json", `{"format":"lichii-bug-bundle","version":1,"parts":[{"path":"x"}]}`},
		{"README.md", "A guide."}}, extra...)...)
}

func makeZIP(entries ...entry) []byte {
	var out bytes.Buffer
	w := zip.NewWriter(&out)
	for _, e := range entries {
		f, err := w.Create(e.name)
		if err == nil {
			_, err = io.WriteString(f, e.data)
		}
		if err != nil {
			panic(err)
		}
	}
	if err := w.Close(); err != nil {
		panic(err)
	}
	return out.Bytes()
}

func pngImage(width, height int) string {
	var out bytes.Buffer
	if err := png.Encode(&out, image.NewGray(image.Rect(0, 0, width, height))); err != nil {
		panic(err)
	}
	return out.String()
}

func randomBytes(size int) []byte {
	data := make([]byte, size)
	_, _ = rand.Read(data)
	return data
}

func gone(path string) bool {
	_, err := os.Stat(path)
	return errors.Is(err, os.ErrNotExist)
}

func captureLog(t *testing.T) *lockedBuffer {
	out := &lockedBuffer{}
	log.SetOutput(out)
	t.Cleanup(func() { log.SetOutput(os.Stderr) })
	return out
}

type lockedBuffer struct {
	mu  sync.Mutex
	buf bytes.Buffer
}

func (b *lockedBuffer) Write(p []byte) (int, error) {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.Write(p)
}

func (b *lockedBuffer) String() string {
	b.mu.Lock()
	defer b.mu.Unlock()
	return b.buf.String()
}
