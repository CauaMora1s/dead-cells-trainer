package main

import (
	"encoding/binary"
	"encoding/json"
	"errors"
	"fmt"
	"io"
	"os"
	"path/filepath"
	"regexp"
	"strings"
)

// Catalog read at runtime from the game's own res.pak (data.cdb + translation .mo).
// Nothing from the game is bundled with the trainer.

type Item struct {
	ID        string   `json:"id"`
	Name      string   `json:"name"`
	Group     int      `json:"group"`
	Cat       string   `json:"cat"`
	Legend    []string `json:"legend"`
	Tier      []string `json:"tier"`
	Droppable bool     `json:"drop"`
	IX        int      `json:"ix"` // icon column/row in the atlas (IconSize px tiles)
	IY        int      `json:"iy"`
}

type Affix struct {
	ID    string `json:"id"`
	Desc  string `json:"desc"`
	Restr int    `json:"restr"` // -1 none, 0 Weapon, 1 Active, 2 WeaponOrActive, 3 Talisman
}

type Catalog struct {
	Items    []Item  `json:"items"`
	Affixes  []Affix `json:"affixes"`
	IconSize int     `json:"iconSize"`
	AtlasW   int     `json:"atlasW"`
	AtlasH   int     `json:"atlasH"`
	atlas    []byte  // PNG read from the user's res.pak, served at /icons.png
}

var catNames = map[int]string{
	0: "Skill", 1: "Skill", 2: "Skill", 3: "Skill",
	4: "Melee weapon", 5: "Ranged weapon", 6: "Shield",
	7: "Amulet", 10: "Consumable", 11: "Valuable",
}

type pakEntry struct{ pos, size int64 }

func readPak(path string, want ...string) (map[string][]byte, error) {
	f, err := os.Open(path)
	if err != nil {
		return nil, err
	}
	defer f.Close()
	hdr := make([]byte, 12)
	if _, err := io.ReadFull(f, hdr); err != nil || string(hdr[:3]) != "PAK" {
		return nil, errors.New("invalid res.pak")
	}
	hs := int64(binary.LittleEndian.Uint32(hdr[4:]))
	h := make([]byte, hs)
	if _, err := f.ReadAt(h, 0); err != nil {
		return nil, err
	}
	files := map[string]pakEntry{}
	o := 12 + 64
	var rd func(path string) error
	rd = func(path string) error {
		if o >= len(h) {
			return errors.New("truncated pak header")
		}
		n := int(h[o])
		name := string(h[o+1 : o+1+n])
		o += 1 + n
		fl := h[o]
		o++
		p := name
		if path != "" {
			p = path + "/" + name
		}
		if fl&1 != 0 {
			c := int(binary.LittleEndian.Uint32(h[o:]))
			o += 4
			for i := 0; i < c; i++ {
				if err := rd(p); err != nil {
					return err
				}
			}
			return nil
		}
		var pos int64
		if fl&2 != 0 {
			pos = int64(binary.LittleEndian.Uint64(h[o:]))
			o += 8
		} else {
			pos = int64(binary.LittleEndian.Uint32(h[o:]))
			o += 4
		}
		files[p] = pakEntry{pos, int64(binary.LittleEndian.Uint32(h[o:]))}
		o += 8
		return nil
	}
	if err := rd(""); err != nil {
		return nil, err
	}
	out := map[string][]byte{}
	for _, w := range want {
		e, ok := files[w]
		if !ok {
			continue
		}
		b := make([]byte, e.size)
		if _, err := f.ReadAt(b, hs+e.pos); err != nil {
			return nil, err
		}
		out[w] = b
	}
	return out, nil
}

func parseMO(b []byte) map[string]string {
	m := map[string]string{}
	if len(b) < 20 || binary.LittleEndian.Uint32(b) != 0x950412de {
		return m
	}
	u := func(o uint32) uint32 { return binary.LittleEndian.Uint32(b[o:]) }
	n, oo, to := u(8), u(12), u(16)
	for i := uint32(0); i < n; i++ {
		l, o := u(oo+8*i), u(oo+8*i+4)
		l2, o2 := u(to+8*i), u(to+8*i+4)
		if int(o+l) <= len(b) && int(o2+l2) <= len(b) {
			m[string(b[o:o+l])] = string(b[o2 : o2+l2])
		}
	}
	return m
}

var reVar = regexp.MustCompile(`::[^:]*::`)
var reTag = regexp.MustCompile(`<[^>]*>|\[[^\]]*\]`)
var reLink = regexp.MustCompile(`\{([^@}]*)@[^}]*\}`)

// LoadCatalog reads items/affixes from <gameDir>/res.pak. lang selects lang/main.<lang>.mo
// (e.g. "en", "pt", "de"); the untranslated source text is French.
func LoadCatalog(gameDir, lang string) (*Catalog, error) {
	moName := "lang/main." + lang + ".mo"
	fs, err := readPak(filepath.Join(gameDir, "res.pak"), "data.cdb", moName, "cardIcons.png")
	if err != nil {
		return nil, err
	}
	if fs["data.cdb"] == nil {
		return nil, errors.New("data.cdb not found in res.pak")
	}
	c, err := buildCatalog(fs["data.cdb"], fs[moName])
	if err == nil {
		if png := fs["cardIcons.png"]; len(png) > 24 && string(png[1:4]) == "PNG" {
			c.atlas = png
			c.AtlasW = int(binary.BigEndian.Uint32(png[16:]))
			c.AtlasH = int(binary.BigEndian.Uint32(png[20:]))
		}
	}
	return c, err
}

func buildCatalog(cdbData, moData []byte) (*Catalog, error) {
	tr := parseMO(moData)
	t := func(s string) string {
		if v, ok := tr[s]; ok && v != "" {
			s = v
		}
		return strings.TrimSpace(s)
	}
	var cdb struct {
		Sheets []struct {
			Name  string            `json:"name"`
			Lines []json.RawMessage `json:"lines"`
		} `json:"sheets"`
	}
	if err := json.Unmarshal(cdbData, &cdb); err != nil {
		return nil, fmt.Errorf("data.cdb: %w", err)
	}
	c := &Catalog{}
	for _, s := range cdb.Sheets {
		switch s.Name {
		case "item":
			for _, raw := range s.Lines {
				var l struct {
					ID, Name, Tier1, Tier2 string
					Group                  int
					Droppable              bool
					LegendAffixes          []struct{ Affix string }
					Icon                   struct{ X, Y, Size int }
				}
				if json.Unmarshal(raw, &l) != nil || l.ID == "" {
					continue
				}
				cat, ok := catNames[l.Group]
				if !ok {
					continue
				}
				it := Item{ID: l.ID, Name: t(l.Name), Group: l.Group, Cat: cat, Droppable: l.Droppable, Legend: []string{}, Tier: []string{}, IX: l.Icon.X, IY: l.Icon.Y}
				if l.Icon.Size > 0 {
					c.IconSize = l.Icon.Size
				}
				if it.Name == "" {
					it.Name = l.ID
				}
				for _, a := range l.LegendAffixes {
					it.Legend = append(it.Legend, a.Affix)
				}
				for _, x := range []string{l.Tier1, l.Tier2} {
					if x != "" {
						it.Tier = append(it.Tier, x)
					}
				}
				c.Items = append(c.Items, it)
			}
		case "affix":
			for _, raw := range s.Lines {
				var l struct {
					ID, Desc        string
					ItemRestriction *int
				}
				if json.Unmarshal(raw, &l) != nil || l.ID == "" || l.ID == "Legendary" {
					continue
				}
				d := reTag.ReplaceAllString(reLink.ReplaceAllString(reVar.ReplaceAllString(t(l.Desc), "X"), "$1"), "")
				r := -1
				if l.ItemRestriction != nil {
					r = *l.ItemRestriction
				}
				c.Affixes = append(c.Affixes, Affix{ID: l.ID, Desc: strings.Join(strings.Fields(d), " "), Restr: r})
			}
		}
	}
	return c, nil
}
