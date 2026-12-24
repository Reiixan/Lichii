package main

import (
	"crypto"
	"crypto/rand"
	"crypto/rsa"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"math/big"
	"net/http"
	"net/http/httptest"
	"strings"
	"sync/atomic"
	"testing"
	"time"
)

func TestDashboardNeedsALogin(t *testing.T) {
	c := testConfig(t.TempDir())
	c.localLogin = false
	s := startServer(t, c)
	for _, path := range []string{"/", "/js/app.js", "/api/v1/me", "/api/v1/reports", "/api/v1/nope"} {
		do(t, "GET", s.dashboard.URL+path, nil, "Cf-Access-Jwt-Assertion", "x.y.z", "Cf-Access-Authenticated-User-Email", "a@b.c").
			want(503, "login_not_configured")
	}
	do(t, "GET", s.dashboard.URL+"/healthz", nil).want(200, "")
}

func TestLocalLogin(t *testing.T) {
	s := startServer(t, testConfig(t.TempDir()))
	do(t, "GET", s.dashboard.URL+"/api/v1/me", nil).want(200, "")
	do(t, "GET", s.dashboard.URL+"/api/v1/me", nil, "CF-Ray", "1").want(401, "login_required")
	r := httptest.NewRequest("GET", "/api/v1/me", nil)
	r.Host = "bugs.example"
	w := httptest.NewRecorder()
	s.dashboardHandler().ServeHTTP(w, r)
	if w.Code != 401 {
		t.Fatalf("a public host name got %d", w.Code)
	}
}

func TestConfiguration(t *testing.T) {
	aud := strings.Repeat("a", 64)
	for name, test := range map[string]struct {
		env map[string]string
		ok  bool
	}{
		"defaults":            {nil, true},
		"access":              {map[string]string{"ACCESS_TEAM_DOMAIN": "x.cloudflareaccess.com", "ACCESS_AUD": aud}, true},
		"team only":           {map[string]string{"ACCESS_TEAM_DOMAIN": "x.cloudflareaccess.com"}, false},
		"audience only":       {map[string]string{"ACCESS_AUD": aud}, false},
		"other issuer":        {map[string]string{"ACCESS_TEAM_DOMAIN": "x.cloudflareaccess.com.evil.example", "ACCESS_AUD": aud}, false},
		"local login":         {map[string]string{"LOCAL_LOGIN": "1"}, true},
		"public local login":  {map[string]string{"LOCAL_LOGIN": "1", "DASHBOARD_ADDR": "0.0.0.0:8780"}, false},
		"both logins":         {map[string]string{"LOCAL_LOGIN": "1", "ACCESS_TEAM_DOMAIN": "x.cloudflareaccess.com", "ACCESS_AUD": aud}, false},
		"ZIP over the limit":  {map[string]string{"MAX_ZIP_MIB": "1025"}, false},
		"storage not numeric": {map[string]string{"STORE_GIB": "20G"}, false},
		"webhook":             {map[string]string{"CAPY_WEBHOOK_URL": "https://api.capy.ai/webhooks/automations/abc_-1", "CAPY_PER_DAY": "3"}, true},
		"webhook elsewhere":   {map[string]string{"CAPY_WEBHOOK_URL": "https://api.capy.ai.evil.example/webhooks/automations/abc"}, false},
		"plain webhook":       {map[string]string{"CAPY_WEBHOOK_URL": "http://api.capy.ai/webhooks/automations/abc"}, false},
		"webhook template":    {map[string]string{"CAPY_WEBHOOK_URL": "https://api.capy.ai/webhooks/automations/"}, false},
		"no sends":            {map[string]string{"CAPY_PER_DAY": "0"}, false},
		"unclear switch":      {map[string]string{"PAUSED": "yes"}, false},
	} {
		t.Run(name, func(t *testing.T) {
			for key, value := range test.env {
				t.Setenv("BUGREPORTS_"+key, value)
			}
			_, err := configFromEnv()
			if (err == nil) != test.ok {
				t.Fatalf("error: %v", err)
			}
			if err != nil && strings.Contains(err.Error(), "abc") {
				t.Fatal("the error prints the webhook address")
			}
		})
	}
}

type accessFixture struct {
	*accessLogin
	key     *rsa.PrivateKey
	served  atomic.Pointer[rsa.PrivateKey]
	fetches atomic.Int32
	down    atomic.Bool
	clock   time.Time
}

func newKeyPair(t *testing.T) *rsa.PrivateKey {
	t.Helper()
	key, err := rsa.GenerateKey(rand.Reader, 2048)
	if err != nil {
		t.Fatal(err)
	}
	return key
}

func encode(raw []byte) string { return base64.RawURLEncoding.EncodeToString(raw) }

func keyID(key *rsa.PrivateKey) string { return digestOf(key.N.Bytes())[:16] }

func newAccess(t *testing.T) *accessFixture {
	t.Helper()
	f := &accessFixture{key: newKeyPair(t), clock: time.Date(2026, 12, 23, 15, 0, 0, 0, time.UTC)}
	f.served.Store(f.key)
	certs := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		f.fetches.Add(1)
		if f.down.Load() {
			w.WriteHeader(500)
			return
		}
		key := f.served.Load()
		_ = json.NewEncoder(w).Encode(map[string]any{"keys": []any{map[string]string{"kid": keyID(key), "kty": "RSA", "alg": "RS256",
			"n": encode(key.N.Bytes()), "e": encode(big.NewInt(int64(key.E)).Bytes())}}})
	}))
	t.Cleanup(certs.Close)
	f.accessLogin = &accessLogin{issuer: "https://team.cloudflareaccess.com", audience: strings.Repeat("a", 64), certs: certs.URL,
		client: certs.Client(), now: func() time.Time { return f.clock }}
	return f
}

func (f *accessFixture) token(t *testing.T, key *rsa.PrivateKey, header, claims map[string]any) string {
	t.Helper()
	head := map[string]any{"alg": "RS256", "kid": keyID(key)}
	body := map[string]any{"iss": f.issuer, "aud": []string{f.audience}, "email": "person@example.com", "exp": f.clock.Unix() + 60,
		"nbf": f.clock.Unix() - 60}
	for name, value := range header {
		head[name] = value
	}
	for name, value := range claims {
		body[name] = value
	}
	rawHead, _ := json.Marshal(head)
	rawBody, _ := json.Marshal(body)
	signed := encode(rawHead) + "." + encode(rawBody)
	digest := sha256.Sum256([]byte(signed))
	signature, err := rsa.SignPKCS1v15(rand.Reader, key, crypto.SHA256, digest[:])
	if err != nil {
		t.Fatal(err)
	}
	return signed + "." + encode(signature)
}

func TestAccessTokens(t *testing.T) {
	f := newAccess(t)
	good := f.token(t, f.key, nil, nil)
	parts := strings.Split(good, ".")
	other := f.token(t, f.key, nil, map[string]any{"email": "someone@else.example"})
	stranger := newKeyPair(t)
	now := f.clock.Unix()
	for name, test := range map[string]struct {
		token, want string
	}{
		"good":             {good, "person@example.com"},
		"one audience":     {f.token(t, f.key, nil, map[string]any{"aud": f.audience}), "person@example.com"},
		"service token":    {f.token(t, f.key, nil, map[string]any{"email": "", "common_name": "backup.access"}), "backup.access"},
		"none":             {"", ""},
		"garbage":          {"a.b.c", ""},
		"no signature":     {parts[0] + "." + parts[1] + ".", ""},
		"swapped claims":   {parts[0] + "." + strings.Split(other, ".")[1] + "." + parts[2], ""},
		"other audience":   {f.token(t, f.key, nil, map[string]any{"aud": []string{strings.Repeat("b", 64)}}), ""},
		"no audience":      {f.token(t, f.key, nil, map[string]any{"aud": nil}), ""},
		"other team":       {f.token(t, f.key, nil, map[string]any{"iss": "https://evil.cloudflareaccess.com"}), ""},
		"expired":          {f.token(t, f.key, nil, map[string]any{"exp": now - 61}), ""},
		"no expiry":        {f.token(t, f.key, nil, map[string]any{"exp": nil}), ""},
		"not yet":          {f.token(t, f.key, nil, map[string]any{"nbf": now + 120}), ""},
		"nobody":           {f.token(t, f.key, nil, map[string]any{"email": ""}), ""},
		"algorithm none":   {f.token(t, f.key, map[string]any{"alg": "none"}, nil), ""},
		"algorithm HS256":  {f.token(t, f.key, map[string]any{"alg": "HS256"}, nil), ""},
		"unknown key":      {f.token(t, stranger, nil, nil), ""},
		"borrowed key ID":  {f.token(t, stranger, map[string]any{"kid": keyID(f.key)}, nil), ""},
		"four parts":       {good + ".x", ""},
		"padded signature": {good + "==", ""},
	} {
		t.Run(name, func(t *testing.T) {
			r := httptest.NewRequest("GET", "/", nil)
			if test.token != "" {
				r.Header.Set("Cf-Access-Jwt-Assertion", test.token)
			}
			got, err := f.person(r)
			if got != test.want || (err == nil) != (test.want != "") {
				t.Fatalf("got %q %v", got, err)
			}
			if err != nil && err != error(errLoginRequired) {
				t.Fatalf("the answer says why: %v", err)
			}
		})
	}
}

func TestAccessKeysRotate(t *testing.T) {
	f := newAccess(t)
	ask := func(token string) error {
		_, err := f.verify(t.Context(), token)
		return err
	}
	if err := ask(f.token(t, f.key, nil, nil)); err != nil {
		t.Fatal(err)
	}
	next := newKeyPair(t)
	f.served.Store(next)
	for range 5 {
		if ask(f.token(t, next, nil, nil)) == nil {
			t.Fatal("fetched keys again within a minute")
		}
	}
	if n := f.fetches.Load(); n != 1 {
		t.Fatalf("%d fetches for unknown keys", n)
	}
	f.clock = f.clock.Add(keysRetry)
	if err := ask(f.token(t, next, nil, nil)); err != nil {
		t.Fatal(err)
	}
	if ask(f.token(t, f.key, nil, nil)) == nil {
		t.Fatal("a withdrawn key still works")
	}
	f.down.Store(true)
	f.clock = f.clock.Add(2 * time.Hour)
	if err := ask(f.token(t, next, nil, nil)); err != nil {
		t.Fatalf("a short outage locked everyone out: %v", err)
	}
	f.clock = f.clock.Add(24 * time.Hour)
	err := ask(f.token(t, next, nil, nil))
	if known, ok := err.(*failure); !ok || known.code != "login_unavailable" {
		t.Fatalf("day-old keys: %v", err)
	}
}
