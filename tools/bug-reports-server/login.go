package main

import (
	"context"
	"crypto"
	"crypto/rsa"
	"crypto/sha256"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"math/big"
	"net"
	"net/http"
	"slices"
	"strings"
	"sync"
	"time"
)

// login says who sent a dashboard request, or refuses it.
type login interface {
	person(*http.Request) (string, error)
}

func newLogin(c config) (login, error) {
	switch {
	case c.accessTeam != "":
		issuer := "https://" + c.accessTeam
		return &accessLogin{issuer: issuer, audience: c.accessAUD, certs: issuer + "/cdn-cgi/access/certs",
			client: &http.Client{Timeout: 10 * time.Second}, now: time.Now}, nil
	case c.localLogin:
		return localLogin{}, nil
	}
	return noLogin{}, nil
}

type noLogin struct{}

func (noLogin) person(*http.Request) (string, error) {
	return "", &failure{status: 503, code: "login_not_configured", message: "the dashboard has no login configured"}
}

func loopback(address string) bool {
	host, _, err := net.SplitHostPort(address)
	if err != nil {
		host = address
	}
	ip := net.ParseIP(strings.Trim(host, "[]"))
	return host == "localhost" || (ip != nil && ip.IsLoopback())
}

// localLogin is for development. The Host check also refuses requests that a tunnel or another site sends here.
type localLogin struct{}

func (localLogin) person(r *http.Request) (string, error) {
	if !loopback(r.Host) || r.Header.Get("CF-Ray") != "" || r.Header.Get("CF-Connecting-IP") != "" {
		return "", errLoginRequired
	}
	return "local", nil
}

var errLoginRequired = &failure{status: 401, code: "login_required", message: "sign in to use the dashboard"}

const (
	keysFresh  = time.Hour
	keysUsable = 24 * time.Hour
	keysRetry  = time.Minute
	clockSlack = time.Minute
)

// accessLogin verifies the token Cloudflare Access adds to every request it lets through.
type accessLogin struct {
	issuer, audience, certs string
	client                  *http.Client
	now                     func() time.Time

	mu      sync.Mutex
	keys    map[string]*rsa.PublicKey
	fetched time.Time
	tried   time.Time
}

func (a *accessLogin) person(r *http.Request) (string, error) {
	token := r.Header.Get("Cf-Access-Jwt-Assertion")
	if token == "" {
		return "", errLoginRequired
	}
	name, err := a.verify(r.Context(), token)
	var known *failure
	if err != nil && !errors.As(err, &known) {
		return "", errLoginRequired
	}
	return name, err
}

func decodeSegment(segment string, value any) error {
	raw, err := base64.RawURLEncoding.DecodeString(segment)
	if err != nil {
		return err
	}
	return json.Unmarshal(raw, value)
}

type audienceList []string

func (a *audienceList) UnmarshalJSON(raw []byte) error {
	var one string
	if json.Unmarshal(raw, &one) == nil {
		*a = audienceList{one}
		return nil
	}
	return json.Unmarshal(raw, (*[]string)(a))
}

func (a *accessLogin) verify(ctx context.Context, token string) (string, error) {
	parts := strings.Split(token, ".")
	if len(parts) != 3 {
		return "", errors.New("not a token")
	}
	var header struct {
		Algorithm string `json:"alg"`
		KeyID     string `json:"kid"`
	}
	if err := decodeSegment(parts[0], &header); err != nil {
		return "", err
	}
	if header.Algorithm != "RS256" {
		return "", errors.New("unexpected algorithm")
	}
	key, err := a.key(ctx, header.KeyID)
	if err != nil {
		return "", err
	}
	signature, err := base64.RawURLEncoding.DecodeString(parts[2])
	if err != nil {
		return "", err
	}
	digest := sha256.Sum256([]byte(parts[0] + "." + parts[1]))
	if err := rsa.VerifyPKCS1v15(key, crypto.SHA256, digest[:], signature); err != nil {
		return "", err
	}
	var claims struct {
		Issuer    string       `json:"iss"`
		Audience  audienceList `json:"aud"`
		Expires   float64      `json:"exp"`
		NotBefore float64      `json:"nbf"`
		Email     string       `json:"email"`
		Service   string       `json:"common_name"`
	}
	if err := decodeSegment(parts[1], &claims); err != nil {
		return "", err
	}
	now := float64(a.now().Unix())
	slack := clockSlack.Seconds()
	if claims.Issuer != a.issuer || !slices.Contains(claims.Audience, a.audience) ||
		now >= claims.Expires+slack || now < claims.NotBefore-slack {
		return "", errors.New("the token is for someone else or another time")
	}
	name := claims.Email
	if name == "" {
		name = claims.Service
	}
	if name = cleanLine(name, maxField); name == "" {
		return "", errors.New("the token names nobody")
	}
	return name, nil
}

// key returns a signing key. Cloudflare rotates them, so an unknown key ID fetches the list again, at most once
// a minute, and a list that can't be refreshed stays usable for a day.
func (a *accessLogin) key(ctx context.Context, id string) (*rsa.PublicKey, error) {
	a.mu.Lock()
	defer a.mu.Unlock()
	now := a.now()
	key, known := a.keys[id]
	if known && now.Sub(a.fetched) < keysFresh {
		return key, nil
	}
	if now.Sub(a.tried) >= keysRetry {
		a.tried = now
		if keys, err := a.fetch(context.WithoutCancel(ctx)); err == nil {
			a.keys, a.fetched = keys, now
			key, known = keys[id]
		}
	}
	switch {
	case now.Sub(a.fetched) >= keysUsable:
		return nil, &failure{status: 503, code: "login_unavailable", message: "the login keys could not be loaded", retry: keysRetry}
	case !known:
		return nil, errors.New("unknown key")
	}
	return key, nil
}

func (a *accessLogin) fetch(ctx context.Context) (map[string]*rsa.PublicKey, error) {
	r, err := http.NewRequestWithContext(ctx, http.MethodGet, a.certs, nil)
	if err != nil {
		return nil, err
	}
	res, err := a.client.Do(r)
	if err != nil {
		return nil, err
	}
	defer res.Body.Close()
	if res.StatusCode != http.StatusOK {
		return nil, fmt.Errorf("HTTP %d", res.StatusCode)
	}
	var list struct {
		Keys []struct {
			ID       string `json:"kid"`
			Type     string `json:"kty"`
			Modulus  string `json:"n"`
			Exponent string `json:"e"`
		} `json:"keys"`
	}
	if err := json.NewDecoder(io.LimitReader(res.Body, 1<<20)).Decode(&list); err != nil {
		return nil, err
	}
	keys := map[string]*rsa.PublicKey{}
	for _, k := range list.Keys {
		n, errN := base64.RawURLEncoding.DecodeString(k.Modulus)
		e, errE := base64.RawURLEncoding.DecodeString(k.Exponent)
		if k.Type != "RSA" || errN != nil || errE != nil || len(n) < 256 || len(e) == 0 || len(e) > 4 {
			continue
		}
		keys[k.ID] = &rsa.PublicKey{N: new(big.Int).SetBytes(n), E: int(new(big.Int).SetBytes(e).Int64())}
	}
	if len(keys) == 0 {
		return nil, errors.New("no usable keys")
	}
	return keys, nil
}
