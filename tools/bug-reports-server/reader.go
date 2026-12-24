package main

import (
	"archive/zip"
	"bufio"
	"bytes"
	"encoding/json"
	"errors"
	"fmt"
	"image"
	_ "image/jpeg"
	_ "image/png"
	"io"
	"os"
	"path"
	"regexp"
	"strings"
	"syscall"
	"unicode"
	"unicode/utf8"
)

// readerVersion goes up when a newer reader gets more out of a ZIP. Stored ZIPs are then read again at startup.
const readerVersion = 2

const (
	bundleFormat     = "lichii-bug-bundle"
	maxEntries       = 20000
	maxUnpacked      = 2 << 30
	maxNameBytes     = 512
	maxManifestBytes = 8 << 20
	maxSummaryBytes  = 512 << 10
	maxModsBytes     = 256 << 10
	maxLogLine       = 64 << 10
	maxBreakageLine  = 4000
	maxFrames        = 64
	maxSettings      = 200
	keptLines        = 100
	keptLineRunes    = 400
	maxImageSide     = 16384
	maxImagePixels   = 50_000_000
	currentLog       = "logs/eden_log.txt"
	previousLog      = "logs/eden_log.txt.old"

	readerCPU = 90
)

var readerMemory uint64 = 256 << 20

type zipFile struct {
	Path     string `json:"path"`
	Bytes    int64  `json:"bytes"`
	Packed   int64  `json:"packed"`
	Deflated bool   `json:"deflated"`
	Offset   int64  `json:"offset"`
	Type     string `json:"type"`
}

const (
	typeText   = "text/plain; charset=utf-8"
	typePNG    = "image/png"
	typeJPEG   = "image/jpeg"
	typeBinary = "application/octet-stream"
)

type breakage struct {
	Kind   string  `json:"kind"`
	Title  string  `json:"title"`
	Key    string  `json:"key"`
	Line   string  `json:"line"`
	Number int     `json:"line_number"`
	Thread string  `json:"thread"`
	Frames []frame `json:"frames"`
}

type frame struct {
	Module string `json:"module"`
	Offset string `json:"offset"`
}

// release is the build's public name from the log, for example "Nightly · 22 Dec 2026 · 20:42 UTC".
type release struct {
	Name string `json:"name"`
	Tag  string `json:"tag"`
}

// logBuild names a build the way bundle.json and an upload do.
type logBuild struct {
	Tag     string `json:"tag"`
	Commit  string `json:"commit"`
	Channel string `json:"channel"`
}

type setting struct {
	Category string  `json:"category"`
	Name     string  `json:"name"`
	Value    string  `json:"value"`
	Global   *string `json:"global"`
	Default  *string `json:"default"`
}

type logDigest struct {
	Lines     int      `json:"lines"`
	Warnings  int      `json:"warnings"`
	Errors    int      `json:"errors"`
	Criticals int      `json:"criticals"`
	Game      string   `json:"program_id"`
	Release   *release `json:"release"`
	// Build is the release that wrote the log. It is nil when the log doesn't say, as for development builds.
	Build    *logBuild `json:"build"`
	Breakage *breakage `json:"failure"`
	Last     []string  `json:"last_lines"`
}

type summary struct {
	Bundle      map[string]any `json:"bundle"`
	Log         *logDigest     `json:"log"`
	PreviousLog *logDigest     `json:"previous_log"`
	Settings    []setting      `json:"settings"`
	Mods        any            `json:"mods"`
}

type reading struct {
	Rejected string    `json:"rejected,omitempty"`
	Files    []zipFile `json:"files"`
	Summary  summary   `json:"summary"`
}

type rejection string

func (r rejection) Error() string { return string(r) }

// readZIPCommand is the child process: one ZIP on standard input, the result as JSON on standard output. It
// opens nothing else, and the kernel ends it when it passes its memory or processor limit.
func readZIPCommand() error {
	for _, limit := range []struct {
		resource int
		value    uint64
	}{{syscall.RLIMIT_CORE, 0}, {syscall.RLIMIT_FSIZE, 0}, {syscall.RLIMIT_CPU, readerCPU}, {syscall.RLIMIT_DATA, readerMemory}} {
		if err := syscall.Setrlimit(limit.resource, &syscall.Rlimit{Cur: limit.value, Max: limit.value}); err != nil {
			return err
		}
	}
	_ = os.WriteFile("/proc/self/oom_score_adj", []byte("1000"), 0)
	_ = syscall.Setpriority(syscall.PRIO_PROCESS, 0, 10)
	info, err := os.Stdin.Stat()
	if err != nil {
		return err
	}
	result, err := inspect(os.Stdin, info.Size())
	var refused rejection
	if errors.As(err, &refused) {
		result = reading{Rejected: string(refused)}
	} else if err != nil {
		return err
	}
	return json.NewEncoder(os.Stdout).Encode(result)
}

var drivePattern = regexp.MustCompile(`^[A-Za-z]:`)

func checkName(name string) error {
	bad := func(why string) error { return rejection(fmt.Sprintf("unsafe name in the ZIP (%s)", why)) }
	switch {
	case !utf8.ValidString(name):
		return bad("not UTF-8")
	case len(name) > maxNameBytes:
		return bad("too long")
	case strings.HasPrefix(name, "/"):
		return bad("absolute path")
	case strings.Contains(name, "\\"):
		return bad("backslash")
	case drivePattern.MatchString(name):
		return bad("drive letter")
	case strings.ContainsFunc(name, unicode.IsControl):
		return bad("control character")
	}
	for part := range strings.SplitSeq(name, "/") {
		if part == "" || part == "." || part == ".." {
			return bad("path is not plain")
		}
	}
	return nil
}

// checkEntries applies the contract's ZIP rules to the directory before anything is unpacked.
func checkEntries(entries []*zip.File, size int64) error {
	if len(entries) > maxEntries {
		return rejection(fmt.Sprintf("more than %d files", maxEntries))
	}
	seen := make(map[string]bool, len(entries))
	var total uint64
	for _, f := range entries {
		dir := strings.HasSuffix(f.Name, "/")
		name := strings.TrimSuffix(f.Name, "/")
		if err := checkName(name); err != nil {
			return err
		}
		kind := f.Mode().Type()
		switch {
		case seen[name]:
			return rejection("the same name twice")
		case kind != 0 && !(dir && kind == os.ModeDir):
			return rejection("a link or special file")
		case f.Flags&0x2041 != 0:
			return rejection("an encrypted file")
		case f.Method != zip.Store && f.Method != zip.Deflate:
			return rejection("an unknown compression method")
		case dir && f.UncompressedSize64 != 0:
			return rejection("a folder with content")
		case f.UncompressedSize64 > maxUnpacked-total:
			return rejection("more than 2 GiB unpacked")
		case f.CompressedSize64 > uint64(size):
			return rejection("a file reaches past the end")
		}
		seen[name] = true
		total += f.UncompressedSize64
	}
	if !seen["bundle.json"] || !seen["README.md"] {
		return rejection("bundle.json or README.md is missing")
	}
	return nil
}

func inspect(src io.ReaderAt, size int64) (reading, error) {
	archive, err := zip.NewReader(src, size)
	if err != nil {
		return reading{}, rejection("not a readable ZIP")
	}
	if err := checkEntries(archive.File, size); err != nil {
		return reading{}, err
	}
	result := reading{Files: make([]zipFile, 0, len(archive.File))}
	for _, f := range archive.File {
		if strings.HasSuffix(f.Name, "/") {
			continue
		}
		offset, err := f.DataOffset()
		if err != nil || offset < 0 || offset > size-int64(f.CompressedSize64) {
			return reading{}, rejection("a damaged file header")
		}
		kind, err := readEntry(f, &result.Summary)
		if err != nil {
			return reading{}, err
		}
		result.Files = append(result.Files, zipFile{Path: f.Name, Bytes: int64(f.UncompressedSize64),
			Packed: int64(f.CompressedSize64), Deflated: f.Method == zip.Deflate, Offset: offset, Type: kind})
	}
	if raw, err := json.Marshal(result.Summary); err != nil {
		return reading{}, err
	} else if len(raw) > maxSummaryBytes {
		result.Summary.Bundle = map[string]any{"omitted": "the summary was too large"}
		result.Summary.Settings, result.Summary.Mods = nil, nil
	}
	return result, nil
}

type countingReader struct {
	src   io.Reader
	count int64
}

func (c *countingReader) Read(p []byte) (int, error) {
	n, err := c.src.Read(p)
	c.count += int64(n)
	return n, err
}

// readEntry unpacks one file to nowhere, which proves its size and checksum, and picks up what the summary needs.
func readEntry(f *zip.File, out *summary) (string, error) {
	damaged := rejection("a damaged file")
	entry, err := f.Open()
	if err != nil {
		return "", damaged
	}
	defer entry.Close()
	counter := &countingReader{src: io.LimitReader(entry, int64(f.UncompressedSize64)+1)}
	body := bufio.NewReaderSize(counter, maxLogLine)
	kind := typeBinary
	switch strings.ToLower(path.Ext(f.Name)) {
	case ".txt", ".md", ".json", ".jsonl", ".log", ".old", ".csv":
		kind = typeText
	case ".png", ".jpg", ".jpeg":
		kind = imageType(body)
	}
	switch f.Name {
	case "bundle.json":
		out.Bundle, err = readManifest(body, f.UncompressedSize64)
	case "settings.txt":
		out.Settings, err = readSettings(body)
	case "mods.json":
		out.Mods, err = readMods(body, f.UncompressedSize64)
	case currentLog:
		out.Log, err = readLog(body)
	case previousLog:
		out.PreviousLog, err = readLog(body)
	}
	if errors.As(err, new(rejection)) {
		return "", err
	}
	if err == nil {
		_, err = io.Copy(io.Discard, body)
	}
	if err != nil || counter.count != int64(f.UncompressedSize64) {
		return "", damaged
	}
	return kind, nil
}

func imageType(body *bufio.Reader) string {
	head, _ := body.Peek(maxLogLine)
	info, format, err := image.DecodeConfig(bytes.NewReader(head))
	if err != nil || info.Width < 1 || info.Height < 1 || info.Width > maxImageSide || info.Height > maxImageSide ||
		info.Width*info.Height > maxImagePixels {
		return typeBinary
	}
	if format == "png" {
		return typePNG
	}
	return typeJPEG
}

func readManifest(body io.Reader, size uint64) (map[string]any, error) {
	if size > maxManifestBytes {
		return nil, rejection("bundle.json is too large")
	}
	raw, err := io.ReadAll(body)
	if err != nil {
		return nil, err
	}
	decoder := json.NewDecoder(bytes.NewReader(raw))
	decoder.UseNumber()
	var manifest map[string]any
	if err := decoder.Decode(&manifest); err != nil {
		return nil, rejection("bundle.json is not valid JSON")
	}
	if manifest["format"] != bundleFormat {
		return nil, rejection("bundle.json is not from Lichii")
	}
	delete(manifest, "parts")
	cleaned, _ := cleanJSON(manifest, 0).(map[string]any)
	return cleaned, nil
}

func readMods(body io.Reader, size uint64) (any, error) {
	if size > maxModsBytes {
		return nil, nil
	}
	raw, err := io.ReadAll(body)
	if err != nil {
		return nil, err
	}
	decoder := json.NewDecoder(bytes.NewReader(raw))
	decoder.UseNumber()
	var mods any
	if decoder.Decode(&mods) != nil {
		return nil, nil
	}
	return cleanJSON(mods, 0), nil
}

var settingPattern = regexp.MustCompile(`^\[([^\]]*)\] (\S+) = (.*?)(?: \(global: (.*?)\))?(?: \(default: (.*?)\))?$`)

// readSettings keeps the settings this game overrides, and those the bundle marks as not the default.
func readSettings(body *bufio.Reader) ([]setting, error) {
	changed := []setting{}
	err := eachLine(body, func(_ int, line string) {
		match := settingPattern.FindStringSubmatchIndex(line)
		if match == nil || len(changed) == maxSettings {
			return
		}
		group := func(n int) *string {
			if match[2*n] < 0 {
				return nil
			}
			text := cleanLine(line[match[2*n]:match[2*n+1]], maxField)
			return &text
		}
		s := setting{*group(1), *group(2), *group(3), group(4), group(5)}
		if s.Global != nil || (s.Default != nil && *s.Default != s.Value) {
			changed = append(changed, s)
		}
	})
	return changed, err
}

// eachLine calls visit for every non-empty line. The rest of a line past maxLogLine is skipped.
func eachLine(body *bufio.Reader, visit func(number int, line string)) error {
	for number := 1; ; number++ {
		raw, err := body.ReadSlice('\n')
		line := string(raw)
		for err == bufio.ErrBufferFull {
			_, err = body.ReadSlice('\n')
		}
		if err != nil && err != io.EOF {
			return err
		}
		if line = strings.TrimRight(line, "\r\n"); line != "" {
			visit(number, line)
		}
		if err == io.EOF {
			return nil
		}
	}
}

// breakages are the log lines that name a failure by themselves. Other critical lines also appear in games that
// run fine, so they never group reports. The groups in each pattern become the key.
var breakages = []struct {
	kind, title string
	pattern     *regexp.Regexp
}{
	{"crash", "Crash at ", regexp.MustCompile(`^Host crash: unhandled exception 0x[0-9a-fA-F]+ at (\S+\+0x[0-9a-fA-F]+)`)},
	{"crash", "Crash: ", regexp.MustCompile(`^Host crash: (.+?) on thread `)},
	{"device_lost", "Graphics driver lost the device in ", regexp.MustCompile(`^Device loss occurred! First seen at (?:.*[/\\])?([^/\\:]+):\d+`)},
	{"gpu_stopped", "The GPU stopped making progress", regexp.MustCompile(`^GPU unresponsive: `)},
	{"out_of_memory", "Graphics driver ran out of memory", regexp.MustCompile(`^The GPU driver ran out of host memory|^No memory for a \d+ byte staging buffer`)},
	{"game_error", "The game stopped itself with error ", regexp.MustCompile(`^Emulated program broke execution! reason=(0x[0-9a-fA-F]+)`)},
	{"unreachable", "Lichii gave up in ", regexp.MustCompile(`^(?:.*[/\\])?([^/\\:]+): unreachable`)},
}

var (
	logPattern  = regexp.MustCompile(`^\[ *(\d+\.\d+)\] (\S+) <(\w+)> [^:]*:\d+:.*?: (.*)$`)
	bootPattern = regexp.MustCompile(`^Booting game: ([0-9A-F]{16})`)
	namePattern = regexp.MustCompile(`^Release: (Nightly · [0-9]{1,2} [A-Z][a-z]{2} [0-9]{4} · [0-9]{2}:[0-9]{2} UTC|Lichii [0-9.]{6,12}) \| (\S+)(?: \| ([0-9a-f]{10,40})\b)?`)
	// The crash handler names the thread and then lists the stack as module+offset.
	threadPattern = regexp.MustCompile(` on thread \d+ "([^"]*)"`)
	framePattern  = regexp.MustCompile(`(\S+)\+(0x[0-9a-fA-F]+)`)
)

func readLog(body *bufio.Reader) (*logDigest, error) {
	digest := &logDigest{Last: []string{}}
	ring := make([]string, 0, keptLines)
	err := eachLine(body, func(number int, line string) {
		digest.Lines = number
		if len(ring) == keptLines {
			ring = append(ring[:0], ring[1:]...)
		}
		ring = append(ring, line)
		digest.add(number, line)
	})
	for _, line := range ring {
		digest.Last = append(digest.Last, cleanLine(line, keptLineRunes))
	}
	return digest, err
}

func (d *logDigest) add(number int, line string) {
	match := logPattern.FindStringSubmatch(line)
	if match == nil {
		return
	}
	level, message := match[3], match[4]
	switch level {
	case "Warning":
		d.Warnings++
	case "Error":
		d.Errors++
	case "Info":
		// A log can hold several games. What counts is the one that ran last.
		if boot := bootPattern.FindStringSubmatch(message); boot != nil {
			d.Game, d.Breakage = boot[1], nil
		} else if name := namePattern.FindStringSubmatch(message); name != nil {
			d.Release = &release{name[1], cleanLine(name[2], maxField)}
			d.Build = nil
			switch commit := name[3]; {
			case stableNumber(name[2]) > 0:
				d.Build = &logBuild{name[2], commit, "stable"}
			case name[2] == "nightly" && commit != "":
				d.Build = &logBuild{"nightly-" + commit[:10], commit, "nightly"}
			}
		}
	case "Critical":
		d.Criticals++
		if d.Breakage == nil {
			d.Breakage = findBreakage(number, line, message)
		}
	}
}

func findBreakage(number int, line, message string) *breakage {
	for _, known := range breakages {
		found := known.pattern.FindStringSubmatch(message)
		if found == nil {
			continue
		}
		b := &breakage{Kind: known.kind, Title: known.title, Line: cleanLine(line, maxBreakageLine), Number: number, Frames: []frame{}}
		if len(found) > 1 {
			b.Key = cleanLine(found[1], maxField)
			b.Title += b.Key
		}
		if thread := threadPattern.FindStringSubmatch(message); thread != nil {
			b.Thread = cleanLine(thread[1], maxField)
		}
		if _, stack, found := strings.Cut(message, "stack:"); found {
			for _, f := range framePattern.FindAllStringSubmatch(stack, maxFrames) {
				b.Frames = append(b.Frames, frame{cleanLine(f[1], maxField), f[2]})
			}
		}
		return b
	}
	return nil
}
