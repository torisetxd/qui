package main

import (
	"bytes"
	"encoding/json"
	"encoding/xml"
	"errors"
	"flag"
	"fmt"
	"go/ast"
	"go/format"
	"go/parser"
	"go/token"
	"io"
	"io/fs"
	"net/http"
	"os"
	"path/filepath"
	"slices"
	"sort"
	"strconv"
	"strings"
	"text/tabwriter"
	"time"
	"unicode"
)

const (
	iconifyCollectionsCDN = "https://cdn.jsdelivr.net/npm/@iconify/json/collections.json"
	iconifyCollectionsFB  = "https://unpkg.com/@iconify/json/collections.json"
	iconifySetCDN         = "https://cdn.jsdelivr.net/npm/@iconify-json/%s/icons.json"
	iconifySetFB          = "https://unpkg.com/@iconify-json/%s/icons.json"
)

type iconifyCollection struct {
	Name   string `json:"name"`
	Total  int    `json:"total"`
	Author struct {
		Name string `json:"name"`
		URL  string `json:"url"`
	} `json:"author"`
	License struct {
		Title string `json:"title"`
		SPDX  string `json:"spdx"`
		URL   string `json:"url"`
	} `json:"license"`
	Category string `json:"category"`
}

type iconifyEntry struct {
	Body   string  `json:"body"`
	Width  float64 `json:"width"`
	Height float64 `json:"height"`
	Left   float64 `json:"left"`
	Top    float64 `json:"top"`
	Rotate int     `json:"rotate"`
	HFlip  bool    `json:"hFlip"`
	VFlip  bool    `json:"vFlip"`
	Hidden bool    `json:"hidden"`
}

type iconifyAlias struct {
	Parent string  `json:"parent"`
	Width  float64 `json:"width"`
	Height float64 `json:"height"`
	Left   float64 `json:"left"`
	Top    float64 `json:"top"`
	Rotate int     `json:"rotate"`
	HFlip  bool    `json:"hFlip"`
	VFlip  bool    `json:"vFlip"`
	Hidden bool    `json:"hidden"`
}

type iconifySet struct {
	Prefix  string                  `json:"prefix"`
	Width   float64                 `json:"width"`
	Height  float64                 `json:"height"`
	Left    float64                 `json:"left"`
	Top     float64                 `json:"top"`
	Icons   map[string]iconifyEntry `json:"icons"`
	Aliases map[string]iconifyAlias `json:"aliases"`
}

type iconSpec struct {
	varName string
	source  string // "pack:icon" or local ".svg" path; empty when preserved raw
	rawSvg  string // populated after resolution or when preserved verbatim
}

func iconsUsage() {
	fmt.Fprintln(os.Stderr, `usage: qui icons <subcommand> [flags] [args]

subcommands:
  add      fetch and write icons into icons_gen.go (or .hpp)
  sync     re-generate icons from existing source comments or a manifest
  search   search icons inside an Iconify pack
  packs    list available Iconify packs
  check    validate qui.NewSvg literals and .svg files against qui's SVG parser`)
}

func runIcons(args []string) error {
	if len(args) == 0 {
		iconsUsage()
		os.Exit(2)
	}
	switch args[0] {
	case "add":
		return iconsAdd(args[1:])
	case "sync":
		return iconsSync(args[1:])
	case "search":
		return iconsSearch(args[1:])
	case "packs":
		return iconsPacks(args[1:])
	case "check":
		return iconsCheck(args[1:])
	case "-h", "--help", "help":
		iconsUsage()
		return nil
	default:
		iconsUsage()
		return fmt.Errorf("unknown subcommand %q", args[0])
	}
}

func iconsAdd(args []string) error {
	flags := flag.NewFlagSet("qui icons add", flag.ExitOnError)
	out := flags.String("o", "icons_gen.go", "output file (.go or .hpp)")
	pkg := flags.String("pkg", "", "Go package name (inferred from target folder when empty)")
	from := flags.String("from", "", "optional manifest file of [var=]source lines")
	replace := flags.Bool("replace", false, "replace existing generated icons instead of merging")
	force := flags.Bool("force", false, "include icons with qui compatibility issues")
	refresh := flags.Bool("refresh", false, "re-download cached Iconify JSON")
	if err := flags.Parse(args); err != nil {
		return err
	}

	var specs []iconSpec
	if *from != "" {
		loaded, err := readManifest(*from)
		if err != nil {
			return err
		}
		specs = append(specs, loaded...)
	}
	for _, arg := range flags.Args() {
		sp, err := parseIconSpec(arg)
		if err != nil {
			return err
		}
		specs = append(specs, sp)
	}
	if len(specs) == 0 {
		return errors.New("pass at least one <pack:icon>, <var=pack:icon>, or -from manifest")
	}

	var existing []iconSpec
	if !*replace && strings.HasSuffix(*out, ".go") {
		var err error
		existing, err = readExistingGoIcons(*out)
		if err != nil && !errors.Is(err, os.ErrNotExist) {
			return err
		}
	}
	merged := mergeIconSpecs(existing, specs)
	return writeIconsFile(*out, *pkg, merged, *force, *refresh)
}

func iconsSync(args []string) error {
	flags := flag.NewFlagSet("qui icons sync", flag.ExitOnError)
	out := flags.String("o", "icons_gen.go", "output file (.go or .hpp)")
	pkg := flags.String("pkg", "", "Go package name (inferred from target folder when empty)")
	from := flags.String("from", "", "manifest file (default: sync sources recorded in -o)")
	force := flags.Bool("force", false, "include icons with qui compatibility issues")
	refresh := flags.Bool("refresh", false, "re-download cached Iconify JSON")
	if err := flags.Parse(args); err != nil {
		return err
	}

	manifest := *from
	if manifest == "" && flags.NArg() > 0 {
		manifest = flags.Arg(0)
	}
	var specs []iconSpec
	var err error
	if manifest != "" {
		specs, err = readManifest(manifest)
	} else {
		specs, err = readExistingGoIcons(*out)
	}
	if err != nil {
		return err
	}
	if len(specs) == 0 {
		return fmt.Errorf("no icons found to sync in %s", *out)
	}
	return writeIconsFile(*out, *pkg, specs, *force, *refresh)
}

func iconsSearch(args []string) error {
	flags := flag.NewFlagSet("qui icons search", flag.ExitOnError)
	limit := flags.Int("n", 40, "maximum results to print")
	refresh := flags.Bool("refresh", false, "re-download cached pack JSON")
	if err := flags.Parse(args); err != nil {
		return err
	}
	if flags.NArg() < 1 {
		return errors.New("usage: qui icons search [-n 40] <pack> [query...]")
	}
	pack := flags.Arg(0)
	terms := make([]string, 0, flags.NArg()-1)
	for _, t := range flags.Args()[1:] {
		terms = append(terms, strings.ToLower(t))
	}

	set, err := loadIconifySet(pack, *refresh)
	if err != nil {
		return err
	}
	names := make([]string, 0, len(set.Icons)+len(set.Aliases))
	for k, v := range set.Icons {
		if !v.Hidden {
			names = append(names, k)
		}
	}
	for k, v := range set.Aliases {
		if !v.Hidden {
			names = append(names, k)
		}
	}
	sort.Strings(names)

	tw := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	shown := 0
	for _, name := range names {
		low := strings.ToLower(name)
		ok := true
		for _, t := range terms {
			if !strings.Contains(low, t) {
				ok = false
				break
			}
		}
		if !ok {
			continue
		}
		svg, err := resolveIconify(set, name)
		status := "ok"
		vb := ""
		if err == nil {
			var issues []string
			var w, h float64
			_, issues, w, h, err = normalizeAndCheckSvg(svg)
			vb = fmt.Sprintf("%gx%g", w, h)
			if err != nil {
				status = "error"
			} else if len(issues) > 0 {
				status = strings.Join(issues, ",")
			}
		} else {
			status = "error"
		}
		fmt.Fprintf(tw, "%s:%s\t%s\t%s\n", pack, name, vb, status)
		shown++
		if *limit > 0 && shown >= *limit {
			break
		}
	}
	return tw.Flush()
}

func iconsPacks(args []string) error {
	flags := flag.NewFlagSet("qui icons packs", flag.ExitOnError)
	limit := flags.Int("n", 40, "maximum packs to print")
	refresh := flags.Bool("refresh", false, "re-download cached collections catalog")
	if err := flags.Parse(args); err != nil {
		return err
	}
	query := strings.ToLower(strings.Join(flags.Args(), " "))
	colls, err := loadCollections(*refresh)
	if err != nil {
		return err
	}
	keys := make([]string, 0, len(colls))
	for k, c := range colls {
		if query == "" ||
			strings.Contains(strings.ToLower(k), query) ||
			strings.Contains(strings.ToLower(c.Name), query) ||
			strings.Contains(strings.ToLower(c.Author.Name), query) ||
			strings.Contains(strings.ToLower(c.Category), query) {
			keys = append(keys, k)
		}
	}
	sort.Strings(keys)
	tw := tabwriter.NewWriter(os.Stdout, 0, 0, 2, ' ', 0)
	for i, k := range keys {
		if *limit > 0 && i >= *limit {
			break
		}
		c := colls[k]
		lic := c.License.SPDX
		if lic == "" {
			lic = c.License.Title
		}
		fmt.Fprintf(tw, "%s\t%d\t%s\t%s\n", k, c.Total, lic, c.Name)
	}
	return tw.Flush()
}

func iconsCheck(args []string) error {
	flags := flag.NewFlagSet("qui icons check", flag.ExitOnError)
	if err := flags.Parse(args); err != nil {
		return err
	}
	roots := flags.Args()
	if len(roots) == 0 {
		roots = []string{"."}
	}

	var badCount, checked int
	for _, root := range roots {
		err := filepath.WalkDir(root, func(path string, d fs.DirEntry, err error) error {
			if err != nil {
				return err
			}
			if d.IsDir() {
				name := d.Name()
				if name == ".git" || name == "node_modules" || name == "dist" || name == "build" {
					return filepath.SkipDir
				}
				return nil
			}
			switch filepath.Ext(path) {
			case ".svg":
				data, err := os.ReadFile(path)
				if err != nil {
					return err
				}
				checked++
				_, issues, _, _, err := normalizeAndCheckSvg(string(data))
				if err != nil {
					fmt.Fprintf(os.Stderr, "%s: invalid SVG: %v\n", path, err)
					badCount++
				} else if len(issues) > 0 {
					fmt.Fprintf(os.Stderr, "%s: %s\n", path, strings.Join(issues, "; "))
					badCount++
				}
			case ".go":
				fset := token.NewFileSet()
				file, err := parser.ParseFile(fset, path, nil, 0)
				if err != nil {
					return nil
				}
				ast.Inspect(file, func(n ast.Node) bool {
					call, ok := n.(*ast.CallExpr)
					if !ok || len(call.Args) != 1 {
						return true
					}
					sel, ok := call.Fun.(*ast.SelectorExpr)
					if !ok || sel.Sel.Name != "NewSvg" {
						return true
					}
					lit, ok := call.Args[0].(*ast.BasicLit)
					if !ok || lit.Kind != token.STRING {
						return true
					}
					svg, err := strconv.Unquote(lit.Value)
					if err != nil {
						return true
					}
					checked++
					_, issues, _, _, err := normalizeAndCheckSvg(svg)
					pos := fset.Position(call.Pos())
					if err != nil {
						fmt.Fprintf(os.Stderr, "%s:%d: invalid SVG: %v\n", path, pos.Line, err)
						badCount++
					} else if len(issues) > 0 {
						fmt.Fprintf(os.Stderr, "%s:%d: %s\n", path, pos.Line, strings.Join(issues, "; "))
						badCount++
					}
					return true
				})
			}
			return nil
		})
		if err != nil {
			return err
		}
	}
	if badCount > 0 {
		return fmt.Errorf("%d of %d SVGs have qui compatibility issues", badCount, checked)
	}
	fmt.Printf("checked %d SVGs: all compatible with qui\n", checked)
	return nil
}

func parseIconSpec(s string) (iconSpec, error) {
	s = strings.TrimSpace(s)
	if s == "" {
		return iconSpec{}, errors.New("empty icon spec")
	}
	if eq := strings.IndexByte(s, '='); eq >= 0 {
		name := strings.TrimSpace(s[:eq])
		src := strings.TrimSpace(s[eq+1:])
		if !isIdent(name) {
			return iconSpec{}, fmt.Errorf("invalid Go identifier %q", name)
		}
		if src == "" {
			return iconSpec{}, fmt.Errorf("missing source after %q=", name)
		}
		return iconSpec{varName: name, source: src}, nil
	}
	return iconSpec{varName: defaultIconVar(s), source: s}, nil
}

func defaultIconVar(src string) string {
	name := src
	if colon := strings.IndexByte(src, ':'); colon >= 0 {
		name = src[colon+1:]
	} else {
		name = strings.TrimSuffix(filepath.Base(src), filepath.Ext(src))
	}
	var b strings.Builder
	b.WriteString("icon")
	upper := true
	for _, r := range name {
		if !unicode.IsLetter(r) && !unicode.IsDigit(r) {
			upper = true
			continue
		}
		if upper {
			b.WriteRune(unicode.ToUpper(r))
			upper = false
		} else {
			b.WriteRune(r)
		}
	}
	return b.String()
}

func isIdent(s string) bool {
	if s == "" {
		return false
	}
	for i, r := range s {
		if !(unicode.IsLetter(r) || r == '_' || (i > 0 && unicode.IsDigit(r))) {
			return false
		}
	}
	return true
}

func readManifest(path string) ([]iconSpec, error) {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil, err
	}
	var out []iconSpec
	for i, line := range strings.Split(string(data), "\n") {
		if hash := strings.IndexByte(line, '#'); hash >= 0 {
			line = line[:hash]
		}
		line = strings.TrimSpace(line)
		if line == "" {
			continue
		}
		sp, err := parseIconSpec(line)
		if err != nil {
			return nil, fmt.Errorf("%s:%d: %w", path, i+1, err)
		}
		out = append(out, sp)
	}
	return out, nil
}

func readExistingGoIcons(path string) ([]iconSpec, error) {
	fset := token.NewFileSet()
	file, err := parser.ParseFile(fset, path, nil, parser.ParseComments)
	if err != nil {
		return nil, err
	}
	var out []iconSpec
	for _, decl := range file.Decls {
		gd, ok := decl.(*ast.GenDecl)
		if !ok || gd.Tok != token.VAR {
			continue
		}
		for _, sp := range gd.Specs {
			vs, ok := sp.(*ast.ValueSpec)
			if !ok || len(vs.Names) != 1 || len(vs.Values) != 1 {
				continue
			}
			call, ok := vs.Values[0].(*ast.CallExpr)
			if !ok || len(call.Args) != 1 {
				continue
			}
			lit, ok := call.Args[0].(*ast.BasicLit)
			if !ok || lit.Kind != token.STRING {
				continue
			}
			svg, err := strconv.Unquote(lit.Value)
			if err != nil {
				continue
			}
			var src string
			if vs.Comment != nil {
				c := strings.TrimSpace(vs.Comment.Text())
				if strings.Contains(c, ":") || strings.HasSuffix(c, ".svg") {
					src = c
				}
			}
			out = append(out, iconSpec{varName: vs.Names[0].Name, source: src, rawSvg: svg})
		}
	}
	return out, nil
}

func mergeIconSpecs(existing, incoming []iconSpec) []iconSpec {
	out := slices.Clone(existing)
	index := make(map[string]int, len(out))
	for i, sp := range out {
		index[sp.varName] = i
	}
	for _, sp := range incoming {
		if i, ok := index[sp.varName]; ok {
			out[i] = sp
		} else {
			index[sp.varName] = len(out)
			out = append(out, sp)
		}
	}
	return out
}

func writeIconsFile(out, pkg string, specs []iconSpec, force, refresh bool) error {
	dir := filepath.Dir(out)
	if pkg == "" && strings.HasSuffix(out, ".go") {
		pkg = inferGoPackage(dir)
	}
	if pkg == "" {
		pkg = "main"
	}

	sets := map[string]*iconifySet{}
	usedPacks := map[string]struct{}{}
	var warnings []string

	for i := range specs {
		sp := &specs[i]
		if sp.source == "" {
			if sp.rawSvg == "" {
				return fmt.Errorf("%s has neither source nor SVG body", sp.varName)
			}
			continue
		}
		var raw string
		if pack, iconName, ok := strings.Cut(sp.source, ":"); ok && !strings.HasSuffix(sp.source, ".svg") {
			set, loaded := sets[pack]
			if !loaded {
				var err error
				set, err = loadIconifySet(pack, refresh)
				if err != nil {
					return err
				}
				sets[pack] = set
			}
			usedPacks[pack] = struct{}{}
			var err error
			raw, err = resolveIconify(set, iconName)
			if err != nil {
				return fmt.Errorf("%s: %w", sp.varName, err)
			}
		} else {
			data, err := os.ReadFile(sp.source)
			if err != nil {
				return fmt.Errorf("%s: %w", sp.varName, err)
			}
			raw = string(data)
		}
		cleaned, issues, _, _, err := normalizeAndCheckSvg(raw)
		if err != nil {
			return fmt.Errorf("%s (%s): %w", sp.varName, sp.source, err)
		}
		if len(issues) > 0 {
			msg := fmt.Sprintf("%s (%s): %s", sp.varName, sp.source, strings.Join(issues, "; "))
			if !force {
				return fmt.Errorf("%s (pass -force to emit anyway)", msg)
			}
			warnings = append(warnings, msg)
		}
		sp.rawSvg = cleaned
	}

	for _, w := range warnings {
		fmt.Fprintln(os.Stderr, "qui icons warning:", w)
	}

	var colls map[string]iconifyCollection
	if len(usedPacks) > 0 {
		colls, _ = loadCollections(refresh)
	}
	packList := make([]string, 0, len(usedPacks))
	for p := range usedPacks {
		packList = append(packList, p)
	}
	sort.Strings(packList)

	var content []byte
	var err error
	if strings.HasSuffix(out, ".hpp") || strings.HasSuffix(out, ".h") {
		content = formatCppIcons(specs, packList, colls)
	} else {
		content, err = formatGoIcons(pkg, specs, packList, colls)
		if err != nil {
			return err
		}
	}

	if err := os.MkdirAll(dir, 0o755); err != nil {
		return err
	}
	if err := os.WriteFile(out, content, 0o644); err != nil {
		return err
	}

	for _, p := range packList {
		if c, ok := colls[p]; ok {
			spdx := c.License.SPDX
			if spdx == "" {
				spdx = c.License.Title
			}
			if strings.Contains(strings.ToUpper(spdx), "CC-BY") || strings.Contains(strings.ToUpper(spdx), "GPL") {
				say("note: %s is licensed %s (%s) — attribution may be required", p, spdx, c.Author.URL)
			}
		}
	}
	fmt.Printf("wrote %d icons to %s\n", len(specs), out)
	return nil
}

func inferGoPackage(dir string) string {
	entries, err := os.ReadDir(dir)
	if err != nil {
		return "main"
	}
	fset := token.NewFileSet()
	for _, e := range entries {
		name := e.Name()
		if e.IsDir() || !strings.HasSuffix(name, ".go") || strings.HasSuffix(name, "_test.go") {
			continue
		}
		f, err := parser.ParseFile(fset, filepath.Join(dir, name), nil, parser.PackageClauseOnly)
		if err == nil && f.Name != nil {
			return f.Name.Name
		}
	}
	return "main"
}

func formatGoIcons(pkg string, specs []iconSpec, packList []string, colls map[string]iconifyCollection) ([]byte, error) {
	var b strings.Builder
	b.WriteString("// Code generated by qui icons; DO NOT EDIT.\n")
	if len(packList) > 0 {
		var packs []string
		for _, p := range packList {
			if c, ok := colls[p]; ok {
				lic := c.License.SPDX
				if lic == "" {
					lic = c.License.Title
				}
				packs = append(packs, fmt.Sprintf("%s (%s, %s)", p, c.Name, lic))
			} else {
				packs = append(packs, p)
			}
		}
		b.WriteString("// Packs: " + strings.Join(packs, "; ") + "\n")
	}
	b.WriteString("package " + pkg + "\n\n")
	b.WriteString("import \"" + quiModule + "\"\n\n")
	b.WriteString("var (\n")
	for _, sp := range specs {
		lit := goStringLiteral(sp.rawSvg)
		if sp.source != "" {
			fmt.Fprintf(&b, "\t%s = qui.NewSvg(%s) // %s\n", sp.varName, lit, sp.source)
		} else {
			fmt.Fprintf(&b, "\t%s = qui.NewSvg(%s)\n", sp.varName, lit)
		}
	}
	b.WriteString(")\n")
	return format.Source([]byte(b.String()))
}

func formatCppIcons(specs []iconSpec, packList []string, colls map[string]iconifyCollection) []byte {
	var b strings.Builder
	b.WriteString("// Code generated by qui icons; DO NOT EDIT.\n")
	if len(packList) > 0 {
		b.WriteString("// Packs: " + strings.Join(packList, ", ") + "\n")
	}
	b.WriteString("#pragma once\n#include \"qui.hpp\"\n\n")
	for _, sp := range specs {
		if sp.source != "" {
			fmt.Fprintf(&b, "// %s\n", sp.source)
		}
		fmt.Fprintf(&b, "inline constexpr qui::Svg %s{R\"(%s)\"};\n", sp.varName, sp.rawSvg)
	}
	return []byte(b.String())
}

func goStringLiteral(s string) string {
	if !strings.ContainsRune(s, '`') && !strings.ContainsRune(s, '\r') {
		return "`" + s + "`"
	}
	return strconv.Quote(s)
}

func iconCacheDir() (string, error) {
	if dir := os.Getenv("QUI_ICON_CACHE"); dir != "" {
		return dir, os.MkdirAll(dir, 0o755)
	}
	root, err := cacheRoot()
	if err != nil {
		return "", err
	}
	dir := filepath.Join(root, "icons")
	return dir, os.MkdirAll(dir, 0o755)
}

func fetchCachedJSON(relPath string, urls []string, refresh bool, dst any) error {
	cacheDir, err := iconCacheDir()
	if err != nil {
		return err
	}
	path := filepath.Join(cacheDir, relPath)
	if !refresh {
		if data, err := os.ReadFile(path); err == nil {
			return json.Unmarshal(data, dst)
		}
	}
	client := &http.Client{Timeout: 30 * time.Second}
	var lastErr error
	for _, u := range urls {
		req, err := http.NewRequest(http.MethodGet, u, nil)
		if err != nil {
			lastErr = err
			continue
		}
		resp, err := client.Do(req)
		if err != nil {
			lastErr = err
			continue
		}
		data, readErr := io.ReadAll(resp.Body)
		resp.Body.Close()
		if resp.StatusCode != http.StatusOK {
			lastErr = fmt.Errorf("%s: HTTP %d", u, resp.StatusCode)
			continue
		}
		if readErr != nil {
			lastErr = readErr
			continue
		}
		if err := json.Unmarshal(data, dst); err != nil {
			lastErr = fmt.Errorf("%s: %w", u, err)
			continue
		}
		if err := os.MkdirAll(filepath.Dir(path), 0o755); err == nil {
			_ = os.WriteFile(path, data, 0o644)
		}
		return nil
	}
	return lastErr
}

func loadCollections(refresh bool) (map[string]iconifyCollection, error) {
	var out map[string]iconifyCollection
	err := fetchCachedJSON(
		"collections.json",
		[]string{iconifyCollectionsCDN, iconifyCollectionsFB},
		refresh,
		&out,
	)
	return out, err
}

func loadIconifySet(pack string, refresh bool) (*iconifySet, error) {
	var out iconifySet
	err := fetchCachedJSON(
		filepath.Join("sets", pack+".json"),
		[]string{fmt.Sprintf(iconifySetCDN, pack), fmt.Sprintf(iconifySetFB, pack)},
		refresh,
		&out,
	)
	if err != nil {
		return nil, fmt.Errorf("load pack %q: %w", pack, err)
	}
	if out.Prefix == "" {
		out.Prefix = pack
	}
	return &out, nil
}

func resolveIconify(set *iconifySet, name string) (string, error) {
	w := set.Width
	if w == 0 {
		w = set.Height
	}
	if w == 0 {
		w = 16
	}
	h := set.Height
	if h == 0 {
		h = 16
	}
	left := set.Left
	top := set.Top

	var chain []iconifyAlias
	cur := name
	for range 10 {
		a, ok := set.Aliases[cur]
		if !ok {
			break
		}
		chain = append(chain, a)
		cur = a.Parent
	}
	ic, ok := set.Icons[cur]
	if !ok {
		return "", fmt.Errorf("icon %q not found in pack %q", name, set.Prefix)
	}
	if ic.Width > 0 {
		w = ic.Width
	}
	if ic.Height > 0 {
		h = ic.Height
	}
	if ic.Left != 0 {
		left = ic.Left
	}
	if ic.Top != 0 {
		top = ic.Top
	}
	rot := ic.Rotate
	hf, vf := ic.HFlip, ic.VFlip
	for _, a := range chain {
		if a.Width > 0 {
			w = a.Width
		}
		if a.Height > 0 {
			h = a.Height
		}
		if a.Left != 0 {
			left = a.Left
		}
		if a.Top != 0 {
			top = a.Top
		}
		rot += a.Rotate
		hf = hf != a.HFlip
		vf = vf != a.VFlip
	}
	rot = ((rot % 4) + 4) % 4

	var tr []string
	cx := left + w/2
	cy := top + h/2
	if rot != 0 {
		tr = append(tr, fmt.Sprintf("rotate(%d %g %g)", 90*rot, cx, cy))
	}
	if hf {
		tr = append(tr, fmt.Sprintf("translate(%g 0) scale(-1 1)", 2*cx))
	}
	if vf {
		tr = append(tr, fmt.Sprintf("translate(0 %g) scale(1 -1)", 2*cy))
	}
	body := ic.Body
	if len(tr) > 0 {
		body = fmt.Sprintf(`<g transform="%s">%s</g>`, strings.Join(tr, " "), body)
	}
	return fmt.Sprintf(`<svg viewBox="%g %g %g %g">%s</svg>`, left, top, w, h, body), nil
}

type svgPaintFrame struct {
	hasStroke      bool
	hasStrokeWidth bool
}

var (
	skippedSvgContainers = map[string]bool{
		"defs": true, "clipPath": true, "mask": true, "symbol": true,
		"linearGradient": true, "radialGradient": true, "pattern": true,
		"filter": true, "marker": true, "text": true, "foreignObject": true,
		"style": true, "script": true,
	}
	metadataSvgTags = map[string]bool{
		"title": true, "desc": true, "metadata": true,
	}
	drawnSvgShapes = map[string]bool{
		"path": true, "circle": true, "ellipse": true, "rect": true,
		"line": true, "polyline": true, "polygon": true,
	}
)

func normalizeAndCheckSvg(raw string) (string, []string, float64, float64, error) {
	dec := xml.NewDecoder(strings.NewReader(raw))
	var out bytes.Buffer
	var stack []svgPaintFrame
	issueSet := map[string]bool{}
	var issues []string
	addIssue := func(msg string) {
		if !issueSet[msg] {
			issueSet[msg] = true
			issues = append(issues, msg)
		}
	}

	var vbW, vbH float64
	var hasRoot, pendingOpen bool
	skipDepth := 0

	flushOpen := func() {
		if pendingOpen {
			out.WriteByte('>')
			pendingOpen = false
		}
	}

	for {
		tok, err := dec.Token()
		if errors.Is(err, io.EOF) {
			break
		}
		if err != nil {
			return "", nil, 0, 0, err
		}
		switch t := tok.(type) {
		case xml.StartElement:
			name := t.Name.Local
			if skipDepth > 0 {
				skipDepth++
				continue
			}
			if metadataSvgTags[name] {
				skipDepth = 1
				continue
			}
			if skippedSvgContainers[name] {
				addIssue("unsupported <" + name + "> (skipped by qui)")
				skipDepth = 1
				continue
			}
			if name == "use" || name == "image" || name == "set" || strings.HasPrefix(name, "animate") {
				addIssue("unsupported <" + name + "> (ignored by qui)")
				skipDepth = 1
				continue
			}

			flushOpen()
			parent := svgPaintFrame{}
			if len(stack) > 0 {
				parent = stack[len(stack)-1]
			}
			cur := parent

			if name == "svg" && !hasRoot {
				hasRoot = true
				var vb string
				var wAttr, hAttr float64
				var rootAttrs []xml.Attr
				for _, a := range t.Attr {
					if a.Name.Space == "xmlns" || a.Name.Local == "xmlns" {
						continue
					}
					switch a.Name.Local {
					case "viewBox":
						vb = strings.TrimSpace(a.Value)
					case "width":
						wAttr = parseNumberPrefix(a.Value)
					case "height":
						hAttr = parseNumberPrefix(a.Value)
					case "class", "id", "aria-hidden", "role", "focusable":
					default:
						na := cleanAttr(a, &cur, addIssue)
						if na.Name.Local != "" {
							rootAttrs = append(rootAttrs, na)
						}
					}
				}
				if vb != "" {
					parts := strings.Fields(strings.ReplaceAll(vb, ",", " "))
					if len(parts) == 4 {
						vbW, _ = strconv.ParseFloat(parts[2], 64)
						vbH, _ = strconv.ParseFloat(parts[3], 64)
					}
				} else if wAttr > 0 && hAttr > 0 {
					vb = fmt.Sprintf("0 0 %g %g", wAttr, hAttr)
					vbW, vbH = wAttr, hAttr
				} else {
					vb = "0 0 24 24"
					vbW, vbH = 24, 24
				}
				out.WriteString(`<svg viewBox="`)
				xml.EscapeText(&out, []byte(vb))
				out.WriteByte('"')
				for _, a := range rootAttrs {
					writeAttr(&out, a)
				}
				pendingOpen = true
				stack = append(stack, cur)
				continue
			}

			var attrs []xml.Attr
			for _, a := range t.Attr {
				if a.Name.Space == "xmlns" || a.Name.Local == "xmlns" || a.Name.Local == "class" || a.Name.Local == "id" {
					continue
				}
				na := cleanAttr(a, &cur, addIssue)
				if na.Name.Local != "" {
					attrs = append(attrs, na)
				}
			}
			if drawnSvgShapes[name] && cur.hasStroke && !cur.hasStrokeWidth && max(vbW, vbH) > 32 {
				addIssue(fmt.Sprintf("omitted stroke-width on %gx%g viewBox (draws hairlines in qui)", vbW, vbH))
			}

			out.WriteByte('<')
			out.WriteString(name)
			for _, a := range attrs {
				writeAttr(&out, a)
			}
			pendingOpen = true
			stack = append(stack, cur)

		case xml.EndElement:
			if skipDepth > 0 {
				skipDepth--
				continue
			}
			if len(stack) > 0 {
				stack = stack[:len(stack)-1]
			}
			if pendingOpen {
				out.WriteString("/>")
				pendingOpen = false
			} else {
				out.WriteString("</")
				out.WriteString(t.Name.Local)
				out.WriteByte('>')
			}
		}
	}

	if !hasRoot {
		return "", nil, 0, 0, errors.New("missing <svg> root element")
	}
	return out.String(), issues, vbW, vbH, nil
}

func cleanAttr(a xml.Attr, cur *svgPaintFrame, addIssue func(string)) xml.Attr {
	key := a.Name.Local
	val := strings.TrimSpace(a.Value)
	switch key {
	case "mask", "clip-path", "filter":
		addIssue("unsupported " + key + " attribute (ignored by qui)")
		return xml.Attr{}
	case "fill", "stroke":
		norm, issue := normalizePaint(key, val)
		if issue != "" {
			addIssue(issue)
		}
		if key == "stroke" {
			cur.hasStroke = norm != "none" && norm != "transparent" && norm != ""
		}
		a.Value = norm
	case "stroke-width":
		if parseNumberPrefix(val) > 0 {
			cur.hasStrokeWidth = true
		}
	case "style":
		a.Value = cleanInlineStyle(val, cur, addIssue)
		if a.Value == "" {
			return xml.Attr{}
		}
	}
	a.Name.Space = ""
	return a
}

func normalizePaint(prop, val string) (string, string) {
	low := strings.ToLower(strings.TrimSpace(val))
	switch low {
	case "", "none", "transparent", "currentcolor":
		return val, ""
	case "white", "#fff", "#ffffff", "#ffff", "#ffffffff":
		return val, prop + "=" + val + " (white knockout paints as solid ink in qui)"
	}
	if strings.HasPrefix(low, "rgb(") || strings.HasPrefix(low, "rgba(") {
		nums := strings.TrimSuffix(strings.TrimPrefix(strings.TrimPrefix(low, "rgba("), "rgb("), ")")
		fields := strings.Split(nums, ",")
		if len(fields) >= 3 && strings.TrimSpace(fields[0]) == "255" && strings.TrimSpace(fields[1]) == "255" && strings.TrimSpace(fields[2]) == "255" {
			return val, prop + "=" + val + " (white knockout paints as solid ink in qui)"
		}
	}
	if strings.HasPrefix(low, "url(") {
		return val, prop + "=" + val + " (paint server ignored by qui)"
	}
	return "currentColor", ""
}

func cleanInlineStyle(style string, cur *svgPaintFrame, addIssue func(string)) string {
	var parts []string
	for _, decl := range strings.Split(style, ";") {
		k, v, ok := strings.Cut(decl, ":")
		if !ok {
			continue
		}
		k = strings.TrimSpace(strings.ToLower(k))
		v = strings.TrimSpace(v)
		switch k {
		case "mask", "clip-path", "filter":
			addIssue("unsupported CSS " + k + " (ignored by qui)")
			continue
		case "fill", "stroke":
			norm, issue := normalizePaint(k, v)
			if issue != "" {
				addIssue(issue)
			}
			if k == "stroke" {
				cur.hasStroke = norm != "none" && norm != "transparent" && norm != ""
			}
			v = norm
		case "stroke-width":
			if parseNumberPrefix(v) > 0 {
				cur.hasStrokeWidth = true
			}
		}
		parts = append(parts, k+":"+v)
	}
	return strings.Join(parts, ";")
}

func writeAttr(b *bytes.Buffer, a xml.Attr) {
	b.WriteByte(' ')
	b.WriteString(a.Name.Local)
	b.WriteString(`="`)
	xml.EscapeText(b, []byte(a.Value))
	b.WriteByte('"')
}

func parseNumberPrefix(s string) float64 {
	s = strings.TrimSpace(s)
	end := 0
	for end < len(s) && ((s[end] >= '0' && s[end] <= '9') || s[end] == '.' || s[end] == '-' || s[end] == '+') {
		end++
	}
	if end == 0 {
		return 0
	}
	v, _ := strconv.ParseFloat(s[:end], 64)
	return v
}
