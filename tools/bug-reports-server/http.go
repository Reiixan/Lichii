package main

import (
	"encoding/json"
	"errors"
	"io"
	"log"
	"math"
	"net/http"
	"runtime"
	"strconv"
	"time"
)

type failure struct {
	status  int
	code    string
	message string
	// retry is sent as Retry-After, rounded up to whole seconds.
	retry time.Duration
	extra map[string]any
}

func (p *failure) Error() string { return p.message }

func invalid(message string) error {
	return &failure{status: 400, code: "invalid_request", message: message}
}

var errNotFound = &failure{status: 404, code: "not_found", message: "not found"}

func reply(w http.ResponseWriter, status int, body any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	_ = json.NewEncoder(w).Encode(body)
}

type endpoint func(http.ResponseWriter, *http.Request) error

func (handle endpoint) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	err := handle(w, r)
	if err == nil {
		return
	}
	var p *failure
	if !errors.As(err, &p) {
		log.Printf("request failed: %v", err)
		p = &failure{status: 500, code: "internal_error", message: "internal server error"}
	}
	if p.retry > 0 {
		w.Header().Set("Retry-After", strconv.Itoa(int(math.Ceil(p.retry.Seconds()))))
	}
	body := map[string]any{"code": p.code, "message": p.message}
	for name, value := range p.extra {
		body[name] = value
	}
	reply(w, p.status, map[string]any{"error": body})
}

func notFound(http.ResponseWriter, *http.Request) error { return errNotFound }

// guard sets the default deadlines and security headers, and keeps a panic from reaching net/http, which
// would print the peer's address. Stack arguments can hold an address too, so only names and lines are logged.
func guard(policy string, next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		defer func() {
			cause := recover()
			if cause == nil {
				return
			}
			if cause != http.ErrAbortHandler {
				log.Printf("panic in a request handler: %T", cause)
				logFrames()
			}
			panic(http.ErrAbortHandler)
		}()
		control := http.NewResponseController(w)
		_ = control.SetReadDeadline(time.Now().Add(30 * time.Second))
		_ = control.SetWriteDeadline(time.Now().Add(2 * time.Minute))
		h := w.Header()
		h.Set("Cache-Control", "no-store")
		h.Set("X-Content-Type-Options", "nosniff")
		h.Set("Content-Security-Policy", policy)
		h.Set("Cross-Origin-Resource-Policy", "same-origin")
		h.Set("Referrer-Policy", "no-referrer")
		next.ServeHTTP(w, r)
	})
}

func logFrames() {
	pcs := make([]uintptr, 32)
	frames := runtime.CallersFrames(pcs[:runtime.Callers(3, pcs)])
	for {
		frame, more := frames.Next()
		log.Printf("  %s:%d", frame.Function, frame.Line)
		if !more {
			return
		}
	}
}

func newHTTPServer(handler http.Handler) *http.Server {
	return &http.Server{Handler: handler, ReadHeaderTimeout: 10 * time.Second, IdleTimeout: time.Minute,
		MaxHeaderBytes: 32 << 10, ErrorLog: log.New(io.Discard, "", 0)}
}

const (
	stallLimit    = time.Minute
	transferLimit = 30 * time.Minute
)

// stallReader fails when no bytes arrive for stallLimit or the whole body takes longer than transferLimit.
type stallReader struct {
	src     io.Reader
	control *http.ResponseController
	end     time.Time
}

func newStallReader(w http.ResponseWriter, r *http.Request) *stallReader {
	return &stallReader{r.Body, http.NewResponseController(w), time.Now().Add(transferLimit)}
}

func (s *stallReader) Read(p []byte) (int, error) {
	deadline := time.Now().Add(stallLimit)
	if deadline.After(s.end) {
		deadline = s.end
	}
	_ = s.control.SetReadDeadline(deadline)
	_ = s.control.SetWriteDeadline(deadline.Add(2 * time.Minute))
	return s.src.Read(p)
}
