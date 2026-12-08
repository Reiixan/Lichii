package main

import (
	"context"
	"database/sql"
	"encoding/json"
	"net/url"
	"regexp"
)

const installableArchiveBytes = 2 << 30

var installableArchiveName = regexp.MustCompile(`(?i)\.(?:zip|rar|7z)$`)

func installableView(q url.Values) (bool, error) {
	if !q.Has("installable") {
		return false, nil
	}
	if q.Get("installable") != "1" {
		return false, invalid("installable must be 1")
	}
	return true, nil
}

func installableGameBananaFile(f gameBananaFile) bool {
	return installableArchiveName.MatchString(f.Name) && f.SizeBytes > 0 && f.SizeBytes <= installableArchiveBytes &&
		string(f.UnsupportedLayout) != "true"
}

func (m *gameBananaMetadata) keepInstallable() bool {
	files := m.Files[:0]
	for _, f := range m.Files {
		if installableGameBananaFile(f) {
			files = append(files, f)
		}
	}
	m.Files = files
	return len(files) != 0
}

func (m *githubMetadata) keepInstallable() bool {
	builds := m.Builds[:0]
	for _, b := range m.Builds {
		if !b.Download.IsZero() {
			builds = append(builds, b)
		}
	}
	m.Builds = builds
	return len(builds) != 0
}

func loadUninstallable(ctx context.Context, tx *sql.Tx) (map[string]bool, error) {
	blocked := make(map[string]bool)
	check := func(query string, keep func(string) (bool, error)) error {
		rows, err := tx.QueryContext(ctx, query)
		if err != nil {
			return err
		}
		defer rows.Close()
		for rows.Next() {
			var id, raw string
			if err := rows.Scan(&id, &raw); err != nil {
				return err
			}
			ok, err := keep(raw)
			if err != nil {
				return err
			}
			if !ok {
				blocked[id] = true
			}
		}
		return rows.Err()
	}
	if err := check("SELECT mod_id, metadata FROM gamebanana", func(raw string) (bool, error) {
		var m gameBananaMetadata
		if err := json.Unmarshal([]byte(raw), &m); err != nil {
			return false, err
		}
		return m.keepInstallable(), nil
	}); err != nil {
		return nil, err
	}
	err := check("SELECT mod_id, builds FROM github", func(raw string) (bool, error) {
		var m githubMetadata
		if err := json.Unmarshal([]byte(raw), &m.Builds); err != nil {
			return false, err
		}
		return m.keepInstallable(), nil
	})
	return blocked, err
}

func (c *catalogData) without(blocked map[string]bool) *catalogData {
	keep := func(rows []*catalogRow) []*catalogRow {
		kept := make([]*catalogRow, 0, len(rows))
		for _, row := range rows {
			if !blocked[row.ID] {
				kept = append(kept, row)
			}
		}
		return kept
	}
	result := &catalogData{games: []game{}, updated: keep(c.updated), named: keep(c.named),
		updatedByTitle: make(map[string][]*catalogRow, len(c.updatedByTitle)),
		namedByTitle:   make(map[string][]*catalogRow, len(c.namedByTitle))}
	for title, rows := range c.updatedByTitle {
		if rows = keep(rows); len(rows) != 0 {
			result.updatedByTitle[title] = rows
		}
	}
	for title, rows := range c.namedByTitle {
		if rows = keep(rows); len(rows) != 0 {
			result.namedByTitle[title] = rows
		}
	}
	for _, g := range c.games {
		if g.ModCount = len(result.updatedByTitle[g.TitleID]); g.ModCount != 0 {
			result.games = append(result.games, g)
		}
	}
	return result
}
