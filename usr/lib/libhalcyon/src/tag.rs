// tag -- a pane's tag as its COMMAND LINE (acme; HALCYON.md 13.7): the split into words,
// what the host of a terminal starts for them, and the search for a program's file that the
// restore tool does itself, on the console path, where the program is its own child.

use alloc::string::String;
use alloc::vec::Vec;

/// A leaf's tag as the argv a host spawns: the tag IS the command line
/// (acme), split on ASCII whitespace -- no quoting, no shell's syntax (a tag
/// that needs either names a shell explicitly). Empty for an empty/blank tag.
pub fn argv_of(tag: &str) -> Vec<&str> {
    tag.split_ascii_whitespace().collect()
}

/// The session's shell.
pub const SHELL: &str = "/bin/ut";

/// What a pane's terminal starts for its tag.
pub fn tile_command(tag: &str, home: Option<&str>) -> Vec<String> {
    hosted(&argv_of(tag), home)
}

/// What the host of a terminal starts for these words: the shell, for none; else the shell
/// too, which runs them (`ut --run`). The session, the terminal, an editor's keys and the
/// person's own /tmp come from it, so a program has here what it has at a prompt. The words
/// stay words: the shell looks for the first one's file and reads nothing into the others.
/// Words that name the shell itself are its own command line.
pub fn hosted<W: AsRef<str>>(words: &[W], home: Option<&str>) -> Vec<String> {
    let first = words.first().map(AsRef::as_ref);
    let own = first.is_none_or(|w| w == "ut" || w.ends_with("/ut"));
    let mut out: Vec<String> = Vec::new();
    out.push(String::from(first.filter(|w| own && w.contains('/')).unwrap_or(SHELL)));
    if let Some(home) = home {
        out.push(String::from("--home"));
        out.push(String::from(home));
    }
    if !own {
        out.push(String::from("--run"));
    }
    out.extend(words.iter().skip(own as usize).map(|w| String::from(w.as_ref())));
    out
}

/// The directories a bare program name is searched in, in order -- the shell's
/// `PROG_DIRS` (`usr/utopia/.../eval/stmt.rs`; a test compares the two, and the
/// PATHs that repeat them), so a saved tag resolves to the same binary the shell would run. The kernel resolves a
/// spawn name relative to the child's CWD (not a `$path` search), so a host
/// must expand a bare name itself.
pub const PROG_DIRS: [&str; 6] = [
    "/bin/",
    "/goroot/bin/",
    "/clade/bin/",
    "/webkit/bin/",
    "/viv/bin/",
    "/viv/abin/",
];

/// The candidate paths for `argv0`, in probe order. A name containing `/` is
/// used verbatim (one candidate); a bare name expands to the PROG_DIRS joins.
/// The caller probes each and, on no hit, spawns the first (`/bin/<name>`)
/// for a clean, shell-identical spawn error.
pub fn prog_candidates(argv0: &str) -> Vec<String> {
    if argv0.contains('/') {
        return alloc::vec![String::from(argv0)];
    }
    PROG_DIRS
        .iter()
        .map(|d| {
            let mut s = String::from(*d);
            s.push_str(argv0);
            s
        })
        .collect()
}

/// The path to spawn for `argv0`: the first candidate `exists` says is
/// there, else the first candidate (so the spawn fails with the error the
/// shell would give for the same name).
pub fn resolve_prog(argv0: &str, exists: impl Fn(&str) -> bool) -> String {
    let cands = prog_candidates(argv0);
    cands
        .iter()
        .find(|c| exists(c))
        .cloned()
        .unwrap_or_else(|| cands.into_iter().next().unwrap_or_default())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn an_empty_tag_is_the_shell_with_the_home() {
        let want = ["/bin/ut", "--home", "/home/cora"];
        assert_eq!(tile_command("", Some("/home/cora")), want);
        assert_eq!(tile_command("  ", None), ["/bin/ut"]);
    }

    #[test]
    fn a_tags_program_is_run_by_the_shell_word_by_word() {
        assert_eq!(
            tile_command("nora  notes.txt;x\t$HOME", Some("/home/cora")),
            ["/bin/ut", "--home", "/home/cora", "--run", "nora", "notes.txt;x", "$HOME"]
        );
        assert_eq!(hosted(&["/bin/cat"], None), ["/bin/ut", "--run", "/bin/cat"]);
        // Only the program's name says that it is the shell.
        assert_eq!(tile_command("cut ut", None), ["/bin/ut", "--run", "cut", "ut"]);
    }

    #[test]
    fn a_tag_that_names_the_shell_is_its_command_line() {
        let home = Some("/home/cora");
        assert_eq!(tile_command("ut", home), ["/bin/ut", "--home", "/home/cora"]);
        // Its own words come last: of an option given twice the shell takes the last.
        assert_eq!(
            tile_command("/bin/ut --home /tmp/x s.ut", home),
            ["/bin/ut", "--home", "/home/cora", "--home", "/tmp/x", "s.ut"]
        );
        assert_eq!(tile_command("/opt/ut", None), ["/opt/ut"]);
    }

    #[test]
    fn the_search_is_the_shells() {
        let shell = include_str!("../../../utopia/libutopia/src/eval/stmt.rs");
        assert_eq!(shell.matches(&alloc::format!("PROG_DIRS: [&str; {}] = {:?};", PROG_DIRS.len(), PROG_DIRS)).count(), 1);
    }

    // The PATH that a session's programs inherit, the boot's own, and what `which --help` says of it.
    #[test]
    fn a_sessions_path_is_the_shells_search() {
        let path = PROG_DIRS.map(|d| d.trim_end_matches('/')).join(":");
        let login = include_str!("../../../login/src/main.rs");
        assert_eq!(login.matches(&alloc::format!("path_val: &[u8] = b\"{path}\";")).count(), 1);
        let joey = include_str!("../../../joey/joey.c");
        assert_eq!(joey.matches(&alloc::format!("const char pc[] = \"{path}\";")).count(), 1);
        let which = include_str!("../../../coreutils/src/bin/which.rs");
        assert_eq!(which.matches(&alloc::format!("seeds {path});")).count(), 1);
    }

    #[test]
    fn resolve_takes_the_first_existing_candidate() {
        assert_eq!(
            resolve_prog("hx", |p| p == "/goroot/bin/hx"),
            "/goroot/bin/hx"
        );
        assert_eq!(resolve_prog("hx", |p| p == "/bin/hx"), "/bin/hx");
        // Nothing found: the shell-identical first candidate.
        assert_eq!(resolve_prog("nope", |_| false), "/bin/nope");
        // A path is used verbatim, existing or not.
        assert_eq!(resolve_prog("./thing", |_| false), "./thing");
    }
}
