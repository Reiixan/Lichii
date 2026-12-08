package main

import (
	"context"
	"net/http"
	"net/http/httptest"
	"slices"
	"strconv"
	"strings"
	"sync/atomic"
	"testing"
)

func TestGameBananaRefresh(t *testing.T) {
	api := newTestAPI(t)
	marked := strings.Replace(gameBananaSample, `"sha256":null`, `"ambiguous_layout":true,"sha256":null`, 1)
	api.put("/gamebanana", marked, 200)
	var body atomic.Value
	body.Store(`{"_bIsWithheld":false,"_bIsTrashed":false,"_bIsPrivate":false,"_aFiles":[
	  {"_idRow":457,"_sFile":"alternate.7z","_nFilesize":1024,"_tsDateAdded":1797000000,
	   "_sDownloadUrl":"https://gamebanana.com/dl/457","_bIsArchived":false,"_sAnalysisResult":"ok","_sAvResult":"clean"},
	  {"_idRow":456,"_sFile":"circuit.zip","_nFilesize":1048576,"_tsDateAdded":1796000000,
	   "_sDownloadUrl":"https://gamebanana.com/dl/456","_bIsArchived":true,"_sAnalysisResult":"ok","_sAvResult":"clean"},
	  {"_idRow":458,"_sFile":"circuit-v2.rar","_nFilesize":2048,"_tsDateAdded":1798000000,
	   "_sDownloadUrl":"https://gamebanana.com/dl/458","_bIsArchived":false,"_sAnalysisResult":"ok","_sAvResult":"clean"},
	  {"_idRow":459,"_sFile":"flagged.zip","_nFilesize":2048,"_tsDateAdded":1799000000,
	   "_sDownloadUrl":"https://gamebanana.com/dl/459","_bIsArchived":false,"_sAnalysisResult":"ok","_sAvResult":"infected"},
	  {"_idRow":460,"_sFile":"elsewhere.zip","_nFilesize":2048,"_tsDateAdded":1799000000,
	   "_sDownloadUrl":"https://example.com/dl/460","_bIsArchived":false,"_sAnalysisResult":"ok","_sAvResult":"clean"}]}`)
	var status atomic.Int32
	status.Store(200)
	upstream := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		if r.URL.Path != "/123" || r.URL.Query().Get("_csvProperties") !=
			"_aFiles,_bIsWithheld,_bIsTrashed,_bIsPrivate,_sName,_sDescription,_sText,_aCategory,_aSuperCategory" {
			http.NotFound(w, r)
			return
		}
		w.WriteHeader(int(status.Load()))
		w.Write([]byte(body.Load().(string)))
	}))
	defer upstream.Close()
	previous := gameBananaAPI
	gameBananaAPI = upstream.URL + "/"
	defer func() { gameBananaAPI = previous }()

	refresh := func(wantChanged int) {
		t.Helper()
		checked, changed, err := api.store.refreshGameBanana(context.Background(), upstream.Client(), 0)
		if err != nil || changed != wantChanged {
			t.Fatalf("refresh = %d checked, %d changed, %v; want %d changed", checked, changed, err, wantChanged)
		}
	}
	refresh(1)
	files := parse[modDetail](t, api.get("/api/v1/mods/gb-123", 200)).External.Files
	if len(files) != 2 || files[0].ID != 458 || files[0].SHA256 != nil || len(files[0].AmbiguousLayout) != 0 ||
		files[1].ID != 457 || string(files[1].AmbiguousLayout) != "true" {
		t.Fatalf("refreshed files = %+v", files)
	}
	refresh(0)

	status.Store(503)
	refresh(0)
	status.Store(200)
	body.Store(`{"_sErrorCode":"NOT_FOUND"}`)
	refresh(0)
	if got := len(parse[modDetail](t, api.get("/api/v1/mods/gb-123", 200)).External.Files); got != 2 {
		t.Fatalf("an upstream error changed the files: %d", got)
	}

	body.Store(`{"_bIsWithheld":true,"_aFiles":[]}`)
	refresh(1)
	api.get("/api/v1/mods/gb-123?installable=1", 404)
	if games := parse[testGamesPage](t, api.get("/api/v1/games?installable=1", 200)); len(games.Games) != 0 {
		t.Fatalf("withheld listing still counted: %+v", games)
	}
	api.get("/api/v1/mods/gb-123", 200)
}

func TestGameBananaUnsupportedLayout(t *testing.T) {
	api := newTestAPI(t)
	api.put("/gamebanana", strings.Replace(gameBananaSample, `"sha256":null`, `"unsupported_layout":"yes","sha256":null`, 1), 400)
	api.put("/gamebanana", strings.Replace(gameBananaSample, `"sha256":null`, `"unsupported_layout":true,"sha256":null`, 1), 200)
	files := parse[modDetail](t, api.get("/api/v1/mods/gb-123?installable=1", 200)).External.Files
	if len(files) != 1 || files[0].ID != 456 {
		t.Fatalf("installable files = %+v", files)
	}
	api.put("/gamebanana", gameBananaSample, 200)
	if files := parse[modDetail](t, api.get("/api/v1/mods/gb-123?installable=1", 200)).External.Files; len(files) != 1 {
		t.Fatalf("a re-import without the marker cleared it: %+v", files)
	}
}

func TestGameBananaRefreshEditionRules(t *testing.T) {
	file := func(id int64, name, description string, added int64) gameBananaRemoteFile {
		return gameBananaRemoteFile{ID: id, Name: name, Description: description, SizeBytes: 1, Added: added,
			DownloadURL: gameBananaOrigin + "/dl/" + strconv.FormatInt(id, 10), Analysis: "ok", Antivirus: "clean"}
	}
	ids := func(files []gameBananaFile) []int64 {
		out := []int64{}
		for _, f := range files {
			out = append(out, f.ID)
		}
		return out
	}
	const before, after = 1750000000, 1760000000
	remote := gameBananaRemoteMod{Name: "Ultrawide", Files: []gameBananaRemoteFile{
		file(1, "ultrawide.zip", "", after), file(2, "ultrawide_switch2.zip", "", after),
		file(3, "ultrawide_v2.zip", "Requires Switch 2", after), file(4, "ultrawide_old.zip", "", before)}}
	if got := ids(currentGameBananaFiles("0100000000010000", nil, remote)); !slices.Equal(got, []int64{1, 4}) {
		t.Fatalf("Switch 1 title kept %v", got)
	}
	if got := ids(currentGameBananaFiles("0400C3F00006E000", nil, remote)); !slices.Equal(got, []int64{1, 2, 3, 4}) {
		t.Fatalf("Switch 2 title kept %v", got)
	}
	if got := ids(currentGameBananaFiles(kirbyOriginal, nil, remote)); !slices.Equal(got, []int64{4}) {
		t.Fatalf("Kirby original kept %v", got)
	}
	remote.Files = append(remote.Files, file(5, "fix_switch1.zip", "", after))
	if got := ids(currentGameBananaFiles(kirbyOriginal, nil, remote)); !slices.Equal(got, []int64{5, 4}) {
		t.Fatalf("Kirby original kept %v", got)
	}
	if got := ids(currentGameBananaFiles(kirbyEdition, nil, remote)); !slices.Equal(got, []int64{1, 2, 3, 4}) {
		t.Fatalf("Kirby edition kept %v", got)
	}
	remote.Tagline = "For the Switch 1 version"
	if got := ids(currentGameBananaFiles(kirbyOriginal, nil, remote)); !slices.Equal(got, []int64{1, 5, 4}) {
		t.Fatalf("Kirby Switch 1 listing kept %v", got)
	}
	remote.Tagline = ""
	remote.Text = "<p>For Switch&nbsp;<b>1</b></p><script>Switch 2</script>"
	if got := ids(currentGameBananaFiles(kirbyOriginal, nil, remote)); !slices.Equal(got, []int64{1, 5, 4}) {
		t.Fatalf("Kirby listing with an HTML description kept %v", got)
	}
	remote.Text = ""
	remote.Files[2].Description = "<i>Requires</i> <b>Switch 2</b>"
	if got := ids(currentGameBananaFiles("0100000000010000", nil, remote)); !slices.Equal(got, []int64{1, 5, 4}) {
		t.Fatalf("Switch 1 title with an HTML file description kept %v", got)
	}
	remote.Tags = []byte(`["Mods",{"_sName":"Switch 1"}]`)
	if got := ids(currentGameBananaFiles(kirbyOriginal, nil, remote)); !slices.Equal(got, []int64{1, 5, 4}) {
		t.Fatalf("Kirby listing tagged Switch 1 kept %v", got)
	}
	botw := gameBananaRemoteMod{Files: []gameBananaRemoteFile{file(6, "mod_cemu.zip", "", after), file(7, "mod.zip", "", after)}}
	if got := ids(currentGameBananaFiles(breathOfWild, nil, botw)); !slices.Equal(got, []int64{7}) {
		t.Fatalf("Breath of the Wild kept %v", got)
	}
}

func TestGameBananaRefreshFetchesKirbyTags(t *testing.T) {
	var profiles atomic.Int32
	upstream := httptest.NewServer(http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		switch r.URL.Path {
		case "/7":
			w.Write([]byte(`{"_sName":"Mod","_aFiles":[]}`))
		case "/9":
			w.Write([]byte(`{"_sName":"Mod","_aFiles":[]}`))
		case "/9/ProfilePage":
			profiles.Add(1)
			w.Write([]byte(`<html>profile</html>`))
		case "/10":
			w.Write([]byte(`{"_sName":"Mod","_aFiles":[{"_idRow":1}]}`))
		case "/10/ProfilePage":
			profiles.Add(1)
			http.Error(w, "gone", http.StatusGone)
		case "/8":
			w.Write([]byte(`{"_bIsWithheld":true,"_aFiles":[]}`))
		case "/7/ProfilePage":
			profiles.Add(1)
			w.Write([]byte(`{"_aTags":[{"_sName":"Switch 1"}]}`))
		default:
			http.NotFound(w, r)
		}
	}))
	defer upstream.Close()
	previous := gameBananaAPI
	gameBananaAPI = upstream.URL + "/"
	defer func() { gameBananaAPI = previous }()
	remote, err := fetchGameBananaMod(context.Background(), upstream.Client(), 7, kirbyOriginal)
	if err != nil || remote.tagText() != "Switch 1" {
		t.Fatalf("Kirby fetch = %q, %v", remote.tagText(), err)
	}
	if _, err := fetchGameBananaMod(context.Background(), upstream.Client(), 7, "0100000000010000"); err != nil ||
		profiles.Load() != 1 {
		t.Fatalf("other titles fetched the profile page: %d, %v", profiles.Load(), err)
	}
	if remote, err := fetchGameBananaMod(context.Background(), upstream.Client(), 8, kirbyOriginal); err != nil ||
		!remote.Withheld || profiles.Load() != 1 {
		t.Fatalf("withheld Kirby listing = %+v, %v, %d profile requests", remote, err, profiles.Load())
	}
	if _, err := fetchGameBananaMod(context.Background(), upstream.Client(), 9, kirbyEdition); err == nil {
		t.Fatal("an HTML profile page was accepted")
	}
	if remote, err := fetchGameBananaMod(context.Background(), upstream.Client(), 10, kirbyEdition); err != nil ||
		len(remote.Files) != 0 || profiles.Load() != 3 {
		t.Fatalf("Kirby listing whose profile is gone = %+v, %v", remote, err)
	}
}

func TestPlainText(t *testing.T) {
	for _, c := range []struct{ in, want string }{
		{"<p>For Switch&nbsp;<b>1</b></p>", "For Switch 1"},
		{"a < b<br/>c\u200b d", "a < b\nc d"},
		{"<style>p{}</style><svg><svg></svg>x</svg>visible", "visible"},
		{"<div>  one  </div><div></div>two", "one\ntwo"},
		{"<svg/>Switch 1", "Switch 1"},
		{"<span title=\"Requires Switch 2 only>Fix", ""},
		{"x <b y", "x"},
		{"a <", "a <"},
		{"<script>x=\"</scripture><svg>\";</script>Requires Switch 2", "Requires Switch 2"},
		{"<span title=\"x > Requires Switch&nbsp;2\" a = 'b>'>General fix</span>", "General fix"},
		{"<!-->Switch 1<!--->Switch<!-- x --!> 1", "Switch 1Switch 1"},
		{"<script>var x=a<b;</SCRIPT>Switch 1", "Switch 1"},
		{"<!-- a > Switch 2 -->Switch 1<!DOCTYPE html><?x?>", "Switch 1"},
	} {
		if got := plainText(c.in, 700); got != c.want {
			t.Errorf("plainText(%q) = %q, want %q", c.in, got, c.want)
		}
	}
	if got := plainText("abcdef", 3); got != "abc" {
		t.Errorf("limit gave %q", got)
	}
}
