package main

// Pre-commit checks: Record-plane immutability against the git INDEX
// (schema R3 + section 5.3 closure fields), and the audit:hard
// dossier-diff advisory. Reads `git show :path` (the staged content),
// never the working tree.

import (
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"sort"
	"strings"
)

func gitOut(root string, args ...string) string {
	cmd := exec.Command("git", args...)
	cmd.Dir = root
	out, _ := cmd.Output() // errors -> empty output, like the reference impl
	return string(out)
}

// mergedParents: the commits a merge in progress brings in (MERGE_HEAD), none
// outside a merge.
func mergedParents(root string) []string {
	p := strings.TrimSpace(gitOut(root, "rev-parse", "--git-path", "MERGE_HEAD"))
	if p == "" {
		return nil
	}
	if !filepath.IsAbs(p) {
		p = filepath.Join(root, p)
	}
	b, err := os.ReadFile(p)
	if err != nil {
		return nil
	}
	return strings.Fields(string(b))
}

// takenFrom: whether the staged file is, byte for byte, one of the merged
// parents' copy. A note both sides added stands as either wrote it; a third
// text, or a merge's own edit, is a change like any other.
func takenFrom(root string, parents []string, path string) bool {
	if len(parents) == 0 {
		return false
	}
	staged := strings.TrimSpace(gitOut(root, "rev-parse", "-q", "--verify", ":"+path))
	for _, c := range parents {
		if staged != "" && staged ==
			strings.TrimSpace(gitOut(root, "rev-parse", "-q", "--verify", c+":"+path)) {
			return true
		}
	}
	return false
}

func stagedChecks(root string, reg *Registry) (fails, warns []string) {
	entries := stagedEntries(root)
	stagedPaths := map[string]bool{}
	for _, e := range entries {
		stagedPaths[e.path] = true
	}
	parents := mergedParents(root)
	addedChgRaw := ""
	for _, e := range entries {
		if e.st == "A" && strings.HasPrefix(e.path, "vault/record/changes/") {
			addedChgRaw += gitOut(root, "show", ":"+e.path)
		}
	}
	for _, e := range entries {
		if e.st != "M" || !strings.HasPrefix(e.path, "vault/record/") {
			continue
		}
		if takenFrom(root, parents, e.path) {
			continue
		}
		oldRaw := gitOut(root, "show", "HEAD:"+e.path)
		newRaw := gitOut(root, "show", ":"+e.path)
		of, ob, okOld := parseFront(oldRaw)
		nf, nb, okNew := parseFront(newRaw)
		if !okOld || !okNew {
			continue
		}
		t := nf.Str("type")
		if t == "arc" && of.Str("status") == "active" {
			continue // arcs are mutable until frozen
		}
		if strings.TrimSpace(ob) != strings.TrimSpace(nb) {
			fails = append(fails, e.path+
				": Record-plane body changed (R3: append-only; "+
				"correct via a superseding note)")
			continue
		}
		changed := map[string]bool{}
		for _, k := range of.Keys() {
			ov, _ := of.Get(k)
			nv, okN := nf.Get(k)
			if !okN || !valueEqual(ov, nv) {
				changed[k] = true
			}
		}
		for _, k := range nf.Keys() {
			if !of.Has(k) {
				changed[k] = true
			}
		}
		allowed := CLOSURE[t]
		var illegal []string
		for k := range changed {
			if !allowed[k] {
				illegal = append(illegal, k)
			}
		}
		if len(illegal) > 0 {
			sort.Strings(illegal)
			fails = append(fails, fmt.Sprintf(
				"%s: non-closure Record fields changed: %s",
				e.path, pyList(illegal)))
			continue
		}
		if len(changed) > 0 {
			noteID := strings.TrimSuffix(filepath.Base(e.path), ".md")
			selfFixup := t == "chg" && len(changed) == 1 && changed["commits"]
			if !selfFixup && !strings.Contains(addedChgRaw, noteID) {
				fails = append(fails, fmt.Sprintf(
					"%s: closure fields %s changed with no staged "+
						"chg-* note linking '%s'",
					e.path, pyList(sortedKeys(changed)), noteID))
			}
		}
	}
	// audit:hard dossier-diff warning for staged chg notes.
	for _, e := range entries {
		if e.st != "A" || !strings.HasPrefix(e.path, "vault/record/changes/") {
			continue
		}
		f, _, ok := parseFront(gitOut(root, "show", ":"+e.path))
		if !ok || f.Len() == 0 {
			continue
		}
		if f.Has("no-dossier-change") {
			continue
		}
		for _, tid := range edgeVals(f, "touched") {
			tn, okT := reg.Get(tid)
			if okT && tn.Front.Str("type") == "sub" &&
				tn.Front.Str("audit") == "hard" && !stagedPaths[tn.Rel] {
				warns = append(warns, fmt.Sprintf(
					"%s: touches audit:hard [[%s]] but %s is not in this "+
						"commit (add a 'no-dossier-change: <why>' field "+
						"if deliberate)", e.path, tid, tn.Rel))
			}
		}
	}
	return fails, warns
}
