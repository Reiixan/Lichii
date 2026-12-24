package main

import (
	"errors"
	"fmt"
	"math"
	"os"
	"regexp"
	"strconv"
	"time"
)

const (
	protocolMaxBytes  = 1 << 30
	partBytes         = 8 << 20
	maxDescription    = 4000
	maxField          = 200
	maxUnfinished     = 20
	addressUnfinished = 3
	addressPerHour    = 10
	addressPerDay     = 30
	uploadExpiry      = 7 * 24 * time.Hour
	silentUpload      = time.Hour
	partSlots         = 24
	partsPerReport    = 2
)

type config struct {
	dir           string
	uploadAddr    string
	dashboardAddr string
	paused        bool
	message       string
	maxBytes      int64
	partBytes     int64
	storeBytes    int64
	dailyBytes    int64
	minFree       int64
	retention     time.Duration
	accessTeam    string
	accessAUD     string
	localLogin    bool
	// capyWebhook is a password: whoever has it can start paid runs. Empty turns sending off.
	capyWebhook string
	capyPerDay  int
	capyTimeout time.Duration
}

var (
	teamPattern     = regexp.MustCompile(`^[a-z0-9-]+\.cloudflareaccess\.com$`)
	audiencePattern = regexp.MustCompile(`^[0-9a-f]{64}$`)
)

func env(name, fallback string) string {
	if value := os.Getenv("BUGREPORTS_" + name); value != "" {
		return value
	}
	return fallback
}

func dataDir() string { return env("DATA_DIR", "data") }

func configFromEnv() (config, error) {
	c := config{dir: dataDir(), uploadAddr: env("UPLOAD_ADDR", "127.0.0.1:8770"),
		dashboardAddr: env("DASHBOARD_ADDR", "127.0.0.1:8780"), message: env("MESSAGE", ""),
		partBytes: partBytes, accessTeam: env("ACCESS_TEAM_DOMAIN", ""), accessAUD: env("ACCESS_AUD", ""),
		capyWebhook: env("CAPY_WEBHOOK_URL", ""), capyTimeout: capyTimeout}
	var errs []error
	number := func(name string, fallback, unit, highest int64) int64 {
		n, err := strconv.ParseInt(env(name, strconv.FormatInt(fallback, 10)), 10, 64)
		if err != nil || n < 1 || n > highest {
			errs = append(errs, fmt.Errorf("BUGREPORTS_%s must be a whole number from 1 to %d", name, highest))
			return 0
		}
		return n * unit
	}
	c.maxBytes = number("MAX_ZIP_MIB", 256, 1<<20, protocolMaxBytes>>20)
	c.storeBytes = number("STORE_GIB", 20, 1<<30, math.MaxInt32)
	c.dailyBytes = number("DAILY_GIB", 10, 1<<30, math.MaxInt32)
	c.minFree = number("MIN_FREE_GIB", 15, 1<<30, math.MaxInt32)
	c.retention = time.Duration(number("RETENTION_DAYS", 90, 1, 3650)) * 24 * time.Hour
	c.capyPerDay = int(number("CAPY_PER_DAY", 5, 1, 100))
	if c.capyWebhook != "" && !validWebhook(c.capyWebhook) {
		errs = append(errs, errors.New("BUGREPORTS_CAPY_WEBHOOK_URL must look like https://api.capy.ai/webhooks/automations/..."))
	}
	flag := func(name string) bool {
		value := env(name, "0")
		if value != "0" && value != "1" {
			errs = append(errs, fmt.Errorf("BUGREPORTS_%s must be 0 or 1", name))
		}
		return value == "1"
	}
	c.paused = flag("PAUSED")
	c.localLogin = flag("LOCAL_LOGIN")
	c.message = clean(c.message, maxField)
	if (c.accessTeam == "") != (c.accessAUD == "") {
		errs = append(errs, errors.New("set both BUGREPORTS_ACCESS_TEAM_DOMAIN and BUGREPORTS_ACCESS_AUD, or neither"))
	} else if c.accessTeam != "" {
		if !teamPattern.MatchString(c.accessTeam) {
			errs = append(errs, errors.New("BUGREPORTS_ACCESS_TEAM_DOMAIN must look like name.cloudflareaccess.com"))
		}
		if !audiencePattern.MatchString(c.accessAUD) {
			errs = append(errs, errors.New("BUGREPORTS_ACCESS_AUD must be 64 lower-case hexadecimal digits"))
		}
		if c.localLogin {
			errs = append(errs, errors.New("BUGREPORTS_LOCAL_LOGIN can't be combined with Cloudflare Access"))
		}
	}
	if c.localLogin && !loopback(c.dashboardAddr) {
		errs = append(errs, errors.New("BUGREPORTS_LOCAL_LOGIN needs a loopback BUGREPORTS_DASHBOARD_ADDR"))
	}
	return c, errors.Join(errs...)
}
