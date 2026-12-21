package main

import (
	"bytes"
	"context"
	"encoding/json"
	"errors"
	"fmt"
	"html"
	"io"
	"log"
	"net/http"
	"regexp"
	"slices"
	"strconv"
	"strings"
	"time"
	"unicode"
	"unicode/utf8"
)

var (
	gameBananaAPI        = "https://gamebanana.com/apiv11/Mod/"
	errGameBananaMissing = errors.New("GameBanana has no such page")
)

const (
	gameBananaRefreshPause = time.Second
	gameBananaMaxResponse  = 1 << 20
	gameBananaMaxFiles     = 8
)

const (
	kirbyOriginal = "01004D300C5AE000"
	kirbyEdition  = "04004D300C5AE001"
	breathOfWild  = "01007EF00011E000"
)

var (
	kirbyEditionSplit = time.Date(2025, 8, 27, 0, 0, 0, 0, time.UTC)
	kirbySwitch1      = regexp.MustCompile(`(?i)(?:^|[^A-Z0-9])(?:switch[ _-]*1|` + kirbyOriginal + `)(?:$|[^A-Z0-9])`)
	switch2           = regexp.MustCompile(`(?i)(?:^|[^A-Z0-9])(?:switch[ _-]*2|nsw?2|sw2|nx2)(?:$|[^A-Z0-9])`)
	wiiU              = regexp.MustCompile(`(?i)(?:^|[^A-Z0-9])(?:wii[ _-]*u|cemu)(?:$|[^A-Z0-9])`)
	switch2Only       = regexp.MustCompile(`(?i)\b(?:switch[ _-]*2[ _-]+(?:edition[ _-]+)?only|(?:only|requires)[ _-]+(?:on[ _-]+)?(?:nintendo[ _-]+)?switch[ _-]*2)\b`)
)

type gameBananaRemoteName struct {
	Name string `json:"_sName"`
}

type gameBananaRemoteFile struct {
	ID          int64  `json:"_idRow"`
	Name        string `json:"_sFile"`
	Description string `json:"_sDescription"`
	SizeBytes   int64  `json:"_nFilesize"`
	Added       int64  `json:"_tsDateAdded"`
	DownloadURL string `json:"_sDownloadUrl"`
	Archived    bool   `json:"_bIsArchived"`
	Analysis    string `json:"_sAnalysisResult"`
	Antivirus   string `json:"_sAvResult"`
}

type gameBananaRemoteMod struct {
	ErrorCode     string                 `json:"_sErrorCode"`
	Name          string                 `json:"_sName"`
	Tagline       string                 `json:"_sDescription"`
	Text          string                 `json:"_sText"`
	Category      gameBananaRemoteName   `json:"_aCategory"`
	SuperCategory gameBananaRemoteName   `json:"_aSuperCategory"`
	Tags          json.RawMessage        `json:"-"`
	Withheld      bool                   `json:"_bIsWithheld"`
	Trashed       bool                   `json:"_bIsTrashed"`
	Private       bool                   `json:"_bIsPrivate"`
	Files         []gameBananaRemoteFile `json:"_aFiles"`
}

func getGameBanana(ctx context.Context, client *http.Client, url string, out any) error {
	r, err := http.NewRequestWithContext(ctx, http.MethodGet, url, nil)
	if err != nil {
		return err
	}
	r.Header.Set("Accept", "application/json")
	r.Header.Set("User-Agent", "Lichii-ModStore/1 (+https://github.com/zortos293/lichii)")
	res, err := client.Do(r)
	if err != nil {
		return err
	}
	defer res.Body.Close()
	if res.StatusCode == http.StatusNotFound || res.StatusCode == http.StatusGone {
		return errGameBananaMissing
	}
	if res.StatusCode != http.StatusOK {
		return fmt.Errorf("HTTP %d", res.StatusCode)
	}
	body, err := io.ReadAll(io.LimitReader(res.Body, gameBananaMaxResponse+1))
	if err != nil {
		return err
	}
	if len(body) > gameBananaMaxResponse {
		return errors.New("response too large")
	}
	return json.Unmarshal(body, out)
}

func fetchGameBananaMod(ctx context.Context, client *http.Client, id int64, titleID string) (gameBananaRemoteMod, error) {
	var remote gameBananaRemoteMod
	base := gameBananaAPI + strconv.FormatInt(id, 10)
	if err := getGameBanana(ctx, client, base+"?_csvProperties=_aFiles,_bIsWithheld,_bIsTrashed,_bIsPrivate,"+
		"_sName,_sDescription,_sText,_aCategory,_aSuperCategory", &remote); err != nil {
		return remote, err
	}
	if remote.ErrorCode != "" {
		return remote, fmt.Errorf("GameBanana error %s", remote.ErrorCode)
	}
	if (titleID == kirbyOriginal || titleID == kirbyEdition) && !remote.Withheld && !remote.Trashed && !remote.Private {
		var profile struct {
			ErrorCode string          `json:"_sErrorCode"`
			Tags      json.RawMessage `json:"_aTags"`
		}
		if err := getGameBanana(ctx, client, base+"/ProfilePage", &profile); errors.Is(err, errGameBananaMissing) {
			remote.Files = nil
			return remote, nil
		} else if err != nil {
			return remote, err
		}
		if profile.ErrorCode != "" {
			return remote, fmt.Errorf("GameBanana error %s", profile.ErrorCode)
		}
		remote.Tags = profile.Tags
	}
	return remote, nil
}

func (m gameBananaRemoteMod) tagText() string {
	var tags []json.RawMessage
	if json.Unmarshal(m.Tags, &tags) != nil {
		return ""
	}
	names := make([]string, 0, len(tags))
	for _, tag := range tags {
		var name string
		var row gameBananaRemoteName
		if json.Unmarshal(tag, &name) == nil {
			names = append(names, name)
		} else if json.Unmarshal(tag, &row) == nil {
			names = append(names, row.Name)
		}
	}
	return strings.Join(names, " ")
}

func fileFilter(titleID string, remote gameBananaRemoteMod) func(gameBananaRemoteFile) bool {
	labels := strings.Join([]string{remote.Name, plainText(remote.Tagline, 240), remote.Category.Name,
		remote.SuperCategory.Name, remote.tagText()}, " ")
	originalListing := (titleID == kirbyOriginal || titleID == kirbyEdition) &&
		kirbySwitch1.MatchString(labels+" "+plainText(remote.Text, 700))
	var wrong []*regexp.Regexp
	if strings.HasPrefix(titleID, "0100") {
		wrong = append(wrong, switch2)
	}
	if titleID == breathOfWild {
		wrong = append(wrong, wiiU)
	}
	return func(f gameBananaRemoteFile) bool {
		for _, pattern := range wrong {
			if pattern.MatchString(f.Name) {
				return false
			}
		}
		description := plainText(f.Description, 240)
		text := f.Name + " " + description
		switch {
		case strings.HasPrefix(titleID, "0100") && switch2Only.MatchString(description):
			return false
		case titleID == kirbyEdition && kirbySwitch1.MatchString(text):
			return false
		case titleID == kirbyOriginal && !originalListing &&
			!time.Unix(f.Added, 0).Before(kirbyEditionSplit) && !kirbySwitch1.MatchString(text):
			return false
		}
		return true
	}
}

var (
	plainHidden = map[string]bool{"script": true, "style": true, "iframe": true, "template": true,
		"object": true, "svg": true}
	plainBreaks = map[string]bool{"br": true, "div": true, "p": true, "li": true, "ul": true, "ol": true,
		"blockquote": true, "pre": true, "hr": true, "h1": true, "h2": true, "h3": true, "h4": true,
		"h5": true, "h6": true, "td": true, "tr": true}
)

func plainText(s string, limit int) string {
	var out strings.Builder
	var hidden []string
	for s != "" {
		i := strings.IndexByte(s, '<')
		for i >= 0 && i+1 < len(s) && !isTagStart(s[i+1]) {
			next := strings.IndexByte(s[i+1:], '<')
			if next < 0 {
				i = -1
			} else {
				i += next + 1
			}
		}
		if i < 0 || i+1 == len(s) {
			i = len(s)
		}
		if len(hidden) == 0 {
			out.WriteString(html.UnescapeString(s[:i]))
		}
		if i == len(s) {
			break
		}
		s = s[i:]
		if strings.HasPrefix(s, "<!--") {
			if s = commentEnd(s[4:]); s == "" {
				break
			}
			continue
		}
		end := tagEnd(s)
		if end < 0 {
			break
		}
		tag := s[1:end]
		s = s[end+1:]
		if tag[0] == '!' || tag[0] == '?' {
			continue
		}
		closing := strings.HasPrefix(tag, "/")
		selfClosing := strings.HasSuffix(tag, "/")
		name := strings.ToLower(strings.TrimPrefix(tag, "/"))
		if j := strings.IndexFunc(name, func(r rune) bool { return r == '/' || unicode.IsSpace(r) }); j >= 0 {
			name = name[:j]
		}
		switch {
		case !closing && plainHidden[name]:
			if selfClosing {
				break
			}
			hidden = append(hidden, name)
			if name == "script" || name == "style" {
				if s = rawTextEnd(s, name); s == "" {
					break
				}
			}
		case len(hidden) > 0:
			if closing && name == hidden[len(hidden)-1] {
				hidden = hidden[:len(hidden)-1]
			}
		case plainBreaks[name]:
			out.WriteByte('\n')
		}
	}
	var lines []string
	for line := range strings.SplitSeq(out.String(), "\n") {
		line = strings.Join(strings.Fields(strings.Map(func(r rune) rune {
			if unicode.IsControl(r) && !unicode.IsSpace(r) || unicode.Is(unicode.Cf, r) {
				return -1
			}
			return r
		}, line)), " ")
		if line = truncateRunes(line, limit); line != "" {
			lines = append(lines, line)
		}
	}
	return truncateRunes(strings.Join(lines, "\n"), limit)
}

func commentEnd(s string) string {
	for _, abrupt := range []string{">", "->"} {
		if strings.HasPrefix(s, abrupt) {
			return s[len(abrupt):]
		}
	}
	end, close := strings.Index(s, "-->"), "-->"
	if bang := strings.Index(s, "--!>"); bang >= 0 && (end < 0 || bang < end) {
		end, close = bang, "--!>"
	}
	if end < 0 {
		return ""
	}
	return s[end+len(close):]
}

func tagEnd(s string) int {
	var quote byte
	last := byte(0)
	for i := 1; i < len(s); i++ {
		c := s[i]
		switch {
		case quote != 0:
			if c == quote {
				quote = 0
			}
		case c == '>':
			return i
		case (c == '"' || c == '\'') && last == '=':
			quote = c
		}
		if quote == 0 && !unicode.IsSpace(rune(c)) {
			last = c
		}
	}
	return -1
}

func rawTextEnd(s, name string) string {
	for i := 0; ; {
		j := strings.Index(s[i:], "</")
		if j < 0 {
			return ""
		}
		i += j
		if after := i + 2 + len(name); len(s) > after && strings.EqualFold(s[i+2:after], name) &&
			strings.IndexByte("\t\n\f\r />", s[after]) >= 0 {
			return s[i:]
		}
		i += 2
	}
}

func isTagStart(c byte) bool {
	return c == '/' || c == '!' || c == '?' || c >= 'a' && c <= 'z' || c >= 'A' && c <= 'Z'
}

func truncateRunes(s string, limit int) string {
	if utf8.RuneCountInString(s) > limit {
		s = string([]rune(s)[:limit])
	}
	return strings.TrimRightFunc(s, unicode.IsSpace)
}

func currentGameBananaFiles(titleID string, previous []gameBananaFile, remote gameBananaRemoteMod) []gameBananaFile {
	files := []gameBananaFile{}
	if remote.Withheld || remote.Trashed || remote.Private {
		return files
	}
	allowed := fileFilter(titleID, remote)
	known := make(map[int64]gameBananaFile, len(previous))
	for _, file := range previous {
		known[file.ID] = file
	}
	for _, f := range remote.Files {
		if f.Archived || f.Analysis != "ok" || f.Antivirus != "clean" || f.ID <= 0 || f.SizeBytes <= 0 ||
			f.Added <= 0 || !validText(f.Name, 240, false) ||
			f.DownloadURL != gameBananaOrigin+"/dl/"+strconv.FormatInt(f.ID, 10) || !allowed(f) {
			continue
		}
		file := gameBananaFile{ID: f.ID, Name: f.Name, SizeBytes: f.SizeBytes,
			UploadedAt: time.Unix(f.Added, 0).UTC(), DownloadURL: f.DownloadURL, BuildIDs: []string{}}
		if old, ok := known[f.ID]; ok {
			file.AmbiguousLayout = old.AmbiguousLayout
			file.UnsupportedLayout = old.UnsupportedLayout
			if old.SizeBytes == f.SizeBytes && old.Name == f.Name {
				file.SHA256, file.BuildIDs = old.SHA256, old.BuildIDs
			}
		}
		files = append(files, file)
	}
	slices.SortStableFunc(files, func(a, b gameBananaFile) int { return b.UploadedAt.Compare(a.UploadedAt) })
	return files[:min(len(files), gameBananaMaxFiles)]
}

func (s *store) refreshGameBanana(ctx context.Context, client *http.Client, pause time.Duration) (checked, changed int, err error) {
	type listing struct {
		id    string
		title string
		raw   string
	}
	var listings []listing
	rows, err := s.db.QueryContext(ctx, "SELECT mod_id, title_id, metadata FROM gamebanana ORDER BY mod_id")
	if err != nil {
		return 0, 0, err
	}
	for rows.Next() {
		var l listing
		if err := rows.Scan(&l.id, &l.title, &l.raw); err != nil {
			rows.Close()
			return 0, 0, err
		}
		listings = append(listings, l)
	}
	rows.Close()
	if err := rows.Err(); err != nil {
		return 0, 0, err
	}
	defer func() {
		if changed != 0 {
			s.invalidateCatalog()
		}
	}()
	for i, l := range listings {
		if i != 0 {
			select {
			case <-ctx.Done():
				return checked, changed, ctx.Err()
			case <-time.After(pause):
			}
		}
		var metadata gameBananaMetadata
		if err := json.Unmarshal([]byte(l.raw), &metadata); err != nil {
			return checked, changed, err
		}
		remote, err := fetchGameBananaMod(ctx, client, metadata.ID, l.title)
		if err != nil {
			if ctx.Err() != nil {
				return checked, changed, ctx.Err()
			}
			log.Printf("GameBanana refresh: %s: %v", l.id, err)
			continue
		}
		checked++
		files := currentGameBananaFiles(l.title, metadata.Files, remote)
		before, err := json.Marshal(metadata.Files)
		if err != nil {
			return checked, changed, err
		}
		after, err := json.Marshal(files)
		if err != nil {
			return checked, changed, err
		}
		if bytes.Equal(before, after) {
			continue
		}
		metadata.Files = files
		updated, err := json.Marshal(metadata)
		if err != nil {
			return checked, changed, err
		}
		result, err := s.db.ExecContext(ctx, "UPDATE gamebanana SET metadata=? WHERE mod_id=? AND metadata=?",
			string(updated), l.id, l.raw)
		if err != nil {
			return checked, changed, err
		}
		if n, err := result.RowsAffected(); err == nil && n == 1 {
			changed++
		}
	}
	return checked, changed, nil
}

func (s *store) refreshGameBananaEvery(ctx context.Context, interval time.Duration) {
	client := &http.Client{Timeout: 20 * time.Second,
		CheckRedirect: func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }}
	wait := time.Minute
	for {
		select {
		case <-ctx.Done():
			return
		case <-time.After(wait):
		}
		wait = interval
		checked, changed, err := s.refreshGameBanana(ctx, client, gameBananaRefreshPause)
		if err != nil && ctx.Err() == nil {
			log.Printf("GameBanana refresh failed after %d listings: %v", checked, err)
			continue
		}
		log.Printf("GameBanana refresh: checked %d listings, updated %d", checked, changed)
	}
}
