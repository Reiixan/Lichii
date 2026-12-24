package main

import (
	"net/http"
	"testing"
)

func TestPageAddresses(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	for path, status := range map[string]int{
		"/": 200, "/reports": 200, "/reports/LR-7K3M-9QXA": 200, "/problems/12": 200, "/app.css": 200, "/js/app.js": 200,
		"/problems/x": 404, "/js/": 404, "/fonts/": 404, "/pages.go": 404,
	} {
		a := do(t, "GET", s.dashboard.URL+path, nil)
		if a.status != status || a.header.Get("Content-Security-Policy") != pagePolicy || a.header.Get("X-Content-Type-Options") != "nosniff" ||
			(status == 200 && a.header.Get("Cache-Control") != "no-store, no-transform") {
			t.Errorf("%s: %d %v", path, a.status, a.header)
		}
	}
	if a := do(t, "POST", s.dashboard.URL+"/reports", nil); a.status != http.StatusMethodNotAllowed {
		t.Errorf("POST: %d", a.status)
	}
}
