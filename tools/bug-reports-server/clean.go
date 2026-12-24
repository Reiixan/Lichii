package main

import (
	"encoding/json"
	"strings"
	"unicode"
	"unicode/utf8"
)

// clean makes untrusted text safe to show as plain text: no control, escape, bidirectional override or
// invisible tag characters. It keeps line breaks, tabs and the joiners that scripts and emoji need.
func clean(s string, limit int) string {
	var b strings.Builder
	kept := 0
	for _, r := range strings.ReplaceAll(s, "\r\n", "\n") {
		switch {
		case r == '\n' || r == '\t':
		case r == '\u2028' || r == '\u2029':
			r = '\n'
		case r == '\u200c' || r == '\u200d' || r == '\u200e' || r == '\u200f':
		case unicode.IsControl(r) || unicode.Is(unicode.Cf, r):
			continue
		}
		if kept == limit {
			b.WriteString("…")
			break
		}
		b.WriteRune(r)
		kept++
	}
	return b.String()
}

func cleanLine(s string, limit int) string {
	return strings.TrimSpace(clean(strings.Map(func(r rune) rune {
		if r == '\n' || r == '\t' {
			return ' '
		}
		return r
	}, s), limit))
}

const (
	maxJSONDepth = 8
	maxJSONItems = 500
	maxJSONText  = 4000
)

// cleanJSON applies clean to every string in a decoded JSON value and bounds its depth and width.
func cleanJSON(value any, depth int) any {
	if depth == maxJSONDepth {
		return nil
	}
	switch v := value.(type) {
	case string:
		return clean(v, maxJSONText)
	case json.Number:
		if len(v) > 64 {
			return nil
		}
		return v
	case []any:
		out := make([]any, 0, min(len(v), maxJSONItems))
		for _, item := range v[:min(len(v), maxJSONItems)] {
			out = append(out, cleanJSON(item, depth+1))
		}
		return out
	case map[string]any:
		out := make(map[string]any, min(len(v), maxJSONItems))
		for name, item := range v {
			if len(out) == maxJSONItems {
				break
			}
			out[cleanLine(name, maxField)] = cleanJSON(item, depth+1)
		}
		return out
	}
	return value
}

func validText(s string, limit int) bool {
	return strings.TrimSpace(s) != "" && utf8.RuneCountInString(s) <= limit
}
