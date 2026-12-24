package main

import (
	"embed"
	"io/fs"
	"net/http"
	"regexp"
	"strings"
)

//go:embed web
var webFiles embed.FS

// pagePolicy lets the pages load only what this server sends. Nothing inline runs, and Trusted Types stop a script
// from turning report text into HTML.
const pagePolicy = "default-src 'none'; script-src 'self'; style-src 'self'; font-src 'self'; img-src 'self'; connect-src 'self'; " +
	"form-action 'none'; base-uri 'none'; frame-ancestors 'none'; require-trusted-types-for 'script'; trusted-types 'none'"

// pageAddress matches the addresses the scripts draw. They all start from the same file.
var pageAddress = regexp.MustCompile(`^/(reports/?|reports/[^/]+/?|problems/[0-9]+/?)$`)

func pages() http.Handler {
	files, err := fs.Sub(webFiles, "web")
	if err != nil {
		panic(err)
	}
	static := http.FileServerFS(files)
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.Method != http.MethodGet && r.Method != http.MethodHead {
			w.Header().Set("Allow", "GET, HEAD")
			http.Error(w, "method not allowed", http.StatusMethodNotAllowed)
			return
		}
		w.Header().Set("Content-Security-Policy", pagePolicy)
		// Cloudflare may otherwise rewrite the pages, and the policy then blocks their scripts.
		w.Header().Set("Cache-Control", "no-store, no-transform")
		if pageAddress.MatchString(r.URL.Path) {
			http.ServeFileFS(w, r, files, "index.html")
			return
		}
		if r.URL.Path != "/" && strings.HasSuffix(r.URL.Path, "/") {
			http.NotFound(w, r)
			return
		}
		static.ServeHTTP(w, r)
	})
}
