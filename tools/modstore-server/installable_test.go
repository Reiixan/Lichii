package main

import (
	"encoding/json"
	"strings"
	"testing"
)

func TestInstallableCatalog(t *testing.T) {
	api := newTestAPI(t)
	pub := api.store.publicHandler()
	packs := strings.NewReplacer(`"id":123`, `"id":124`, "mods/123", "mods/124", "Circuit sample", "Merge packs",
		"circuit.zip", "climate.bnp", "alternate.7z", "stamina.bnp", "dl/456", "dl/458", "dl/457", "dl/459",
		`"id":456`, `"id":458`, `"id":457`, `"id":459`).Replace(gameBananaSample)
	api.put("/gamebanana", gameBananaSample, 200)
	api.put("/gamebanana", packs, 200)
	partial := gitHubFixture("gh-partial", "Partial builds")
	partial.Builds[0].Download = githubOptional[githubDownload]{&githubDownload{
		Path: "cheats/1234567890ABCDEF.txt", SizeBytes: 64, SHA256: strings.Repeat("ab", 32), Kind: "cheat", Tag: githubOptional[string]{new(string)}}}
	*partial.Builds[0].Download.value.Tag.value = "60 FPS"
	linkOnly := gitHubFixture("gh-link-only", "Link only")
	api.put("/github", gitHubBody(t, githubGameInput{testGitHubTitle, "Fixture game", []githubModInput{partial, linkOnly}}), 200)

	ids := func(path string, features ...string) []string {
		t.Helper()
		var result []string
		for _, m := range parse[testModsPage](t, gitHubRequest(t, pub, "GET", path, "", 200, features...)).Mods {
			result = append(result, m.ID)
		}
		return result
	}
	counts := func(path string, features ...string) map[string]int {
		t.Helper()
		result := map[string]int{}
		for _, g := range parse[testGamesPage](t, gitHubRequest(t, pub, "GET", path, "", 200, features...)).Games {
			result[g.TitleID] = g.ModCount
		}
		return result
	}
	if got := strings.Join(ids("/api/v1/mods?sort=name", "github-v1"), ","); got != "gb-123,gh-link-only,gb-124,gh-partial" {
		t.Fatalf("full catalog = %s", got)
	}
	if got := strings.Join(ids("/api/v1/mods?sort=name&installable=1", "github-v1"), ","); got != "gb-123,gh-partial" {
		t.Fatalf("installable catalog = %s", got)
	}
	if got := strings.Join(ids("/api/v1/mods?sort=name&installable=1"), ","); got != "gb-123" {
		t.Fatalf("installable legacy catalog = %s", got)
	}
	if got := counts("/api/v1/games?installable=1", "github-v1"); len(got) != 2 || got["0400C3F00006E000"] != 1 || got[testGitHubTitle] != 1 {
		t.Fatalf("installable game counts = %v", got)
	}
	if got := counts("/api/v1/games", "github-v1"); got["0400C3F00006E000"] != 2 || got[testGitHubTitle] != 2 {
		t.Fatalf("full game counts = %v", got)
	}

	type builds struct {
		GitHub struct {
			Builds []struct {
				ID       string          `json:"id"`
				Download json.RawMessage `json:"download"`
			} `json:"builds"`
		} `json:"github"`
	}
	full := parse[builds](t, gitHubRequest(t, pub, "GET", "/api/v1/mods/gh-partial", "", 200, "github-v1"))
	kept := parse[builds](t, gitHubRequest(t, pub, "GET", "/api/v1/mods/gh-partial?installable=1", "", 200, "github-v1"))
	if len(full.GitHub.Builds) != 2 || len(kept.GitHub.Builds) != 1 || len(kept.GitHub.Builds[0].Download) == 0 {
		t.Fatalf("installable GitHub detail = %+v, full = %+v", kept, full)
	}
	gitHubRequest(t, pub, "GET", "/api/v1/mods/gh-link-only?installable=1", "", 404, "github-v1")
	gitHubRequest(t, pub, "GET", "/api/v1/mods/gh-link-only", "", 200, "github-v1")
	gitHubRequest(t, pub, "GET", "/api/v1/mods/gb-124?installable=1", "", 404)
	gitHubRequest(t, pub, "GET", "/api/v1/mods/gb-124", "", 200)
	files := parse[modDetail](t, gitHubRequest(t, pub, "GET", "/api/v1/mods/gb-123?installable=1", "", 200)).External.Files
	if len(files) != 2 {
		t.Fatalf("installable GameBanana files = %+v", files)
	}
	for _, path := range []string{"/api/v1/mods?installable=0", "/api/v1/games?installable=true",
		"/api/v1/mods/gb-123?installable=1&installable=1", "/api/v1/mods/gb-123?limit=1"} {
		gitHubRequest(t, pub, "GET", path, "", 400, "github-v1")
	}
}

func TestInstallableGameBananaFile(t *testing.T) {
	for _, test := range []struct {
		name string
		size int64
		want bool
	}{
		{"mod.zip", 1, true}, {"MOD.RAR", 1, true}, {"mod.7z", installableArchiveBytes, true},
		{"mod.7z", installableArchiveBytes + 1, false}, {"mod.bnp", 1, false}, {"mod.ips", 1, false},
		{"mod.zip", 0, false}, {"mod.zip.exe", 1, false},
	} {
		if got := installableGameBananaFile(gameBananaFile{Name: test.name, SizeBytes: test.size}); got != test.want {
			t.Errorf("%s (%d bytes) = %v, want %v", test.name, test.size, got, test.want)
		}
	}
}
