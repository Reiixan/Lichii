package main

import (
	"hash/maphash"
	"net"
	"net/http"
	"net/netip"
	"sync"
	"time"
)

// limiter counts per sender in memory only. It holds a hash with a random per-process seed, never the address.
type limiter struct {
	mu      sync.Mutex
	seed    maphash.Seed
	created map[uint64][]time.Time
	open    map[string]uint64
}

func newLimiter() *limiter {
	return &limiter{seed: maphash.MakeSeed(), created: map[uint64][]time.Time{}, open: map[string]uint64{}}
}

// sender reads the address Cloudflare puts on each request, or the peer's when there is none.
func (l *limiter) sender(r *http.Request) uint64 {
	address, err := netip.ParseAddr(r.Header.Get("CF-Connecting-IP"))
	if err != nil {
		host, _, _ := net.SplitHostPort(r.RemoteAddr)
		address, _ = netip.ParseAddr(host)
	}
	address = address.Unmap().WithZone("")
	bits := 32
	if address.Is6() {
		bits = 64
	}
	prefix, _ := address.Prefix(bits)
	return maphash.Comparable(l.seed, prefix)
}

func (l *limiter) check(sender uint64, now time.Time) error {
	l.mu.Lock()
	defer l.mu.Unlock()
	unfinished := 0
	for _, owner := range l.open {
		if owner == sender {
			unfinished++
		}
	}
	if unfinished >= addressUnfinished {
		return &failure{status: 429, code: "rate_limited", message: "finish or cancel an upload first", retry: 5 * time.Minute}
	}
	times := l.created[sender]
	for _, rule := range []struct {
		count  int
		window time.Duration
	}{{addressPerDay, 24 * time.Hour}, {addressPerHour, time.Hour}} {
		if len(times) < rule.count {
			continue
		}
		if wait := times[len(times)-rule.count].Add(rule.window).Sub(now); wait > 0 {
			return &failure{status: 429, code: "rate_limited", message: "too many reports, try again later", retry: wait}
		}
	}
	return nil
}

func (l *limiter) add(sender uint64, id string, now time.Time) {
	l.mu.Lock()
	defer l.mu.Unlock()
	for owner, times := range l.created {
		if now.Sub(times[len(times)-1]) >= 24*time.Hour {
			delete(l.created, owner)
		}
	}
	times := append(l.created[sender], now)
	l.created[sender] = times[max(0, len(times)-addressPerDay):]
	l.open[id] = sender
}

func (l *limiter) finish(id string) {
	l.mu.Lock()
	defer l.mu.Unlock()
	delete(l.open, id)
}
