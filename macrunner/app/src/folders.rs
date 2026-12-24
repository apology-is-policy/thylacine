// The folders a person shares with the guest (docs/MAC-RUNNER.md 4.4), as the menu has them: each gets a
// name of its own for /mnt/mac/folders, and those the person chose are kept for the next run, in a file
// beside their system with a line for each as --share takes it.
use std::fs;
use std::io::{ErrorKind, Write};
use std::path::{Path, PathBuf};
use std::sync::Arc;

use crate::interop::{Share, Shares};

pub struct Folders {
    shares: Arc<Shares>,
    /// Where they are kept, if they are.
    file: Option<PathBuf>,
    /// Those that are this run's alone (--share).
    given: Vec<Share>,
}

impl Folders {
    pub fn new(given: Vec<Share>, file: Option<PathBuf>) -> Result<Folders, String> {
        let shares = Shares::new(given.clone())?;
        if let Some(file) = &file {
            let at = |e: &dyn std::fmt::Display| format!("{}: {e}", file.display());
            let kept = match fs::read_to_string(file) {
                Err(e) if e.kind() == ErrorKind::NotFound => String::new(),
                read => read.map_err(|e| at(&e))?,
            };
            for line in kept.lines().filter(|l| !l.is_empty()) {
                // The rest are still theirs.
                if let Err(e) = Share::parse(line).and_then(|s| shares.add(s)) {
                    eprintln!("thylacine-mac: {}", at(&e));
                }
            }
        }
        Ok(Folders {
            shares: Arc::new(shares),
            file,
            given,
        })
    }

    pub fn shares(&self) -> Arc<Shares> {
        self.shares.clone()
    }

    pub fn list(&self) -> Vec<Share> {
        self.shares.list()
    }

    /// Share the folder, for the guest to read and change, under its own name or the first free one like it.
    pub fn share(&self, path: &Path) -> Result<(), String> {
        let list = self.list();
        if let Some(s) = list.iter().find(|s| s.path == path) {
            return Err(format!("This folder is shared already, as “{}”.", s.name));
        }
        let own = path.file_name().unwrap_or(path.as_os_str());
        // In the guest it is one name in a path, and in the file it ends at the first `=`.
        let own = own.to_string_lossy().replace(['/', '=', '\n', '\0'], "-");
        let taken = |name: &str| list.iter().any(|s| s.name == name);
        let mut name = own.clone();
        let mut n = 2;
        while taken(&name) {
            name = format!("{own}-{n}");
            n += 1;
        }
        let share = Share {
            name,
            path: path.to_path_buf(),
            read_only: false,
        };
        let line = share.argument();
        self.shares.add(share)?;
        self.keep()?;
        line.map(|_| ())
    }

    pub fn set_read_only(&self, name: &str, read_only: bool) -> Result<(), String> {
        self.shares.set_read_only(name, read_only);
        self.keep()
    }

    pub fn stop(&self, name: &str) -> Result<(), String> {
        self.shares.stop(name);
        self.keep()
    }

    // The list on the screen is right whatever becomes of the file.
    fn keep(&self) -> Result<(), String> {
        let Some(file) = &self.file else {
            return Ok(());
        };
        let given = |s: &Share| {
            self.given
                .iter()
                .any(|g| (&g.name, &g.path) == (&s.name, &s.path))
        };
        let mut lines = String::new();
        // One that is no line of text was said to be so when it was shared. The rest are kept without it.
        for line in self
            .list()
            .iter()
            .filter(|s| !given(s))
            .flat_map(Share::argument)
        {
            lines += &line;
            lines.push('\n');
        }
        let new = file.with_extension("new");
        let write = || {
            let mut f = fs::File::create(&new)?;
            f.write_all(lines.as_bytes())?;
            f.sync_all()?;
            fs::rename(&new, file)
        };
        write().map_err(|e| {
            format!(
                "The shared folders will not be remembered: {}: {e}",
                file.display()
            )
        })
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    struct Dir(PathBuf);
    impl Dir {
        fn new(name: &str) -> Dir {
            let d = std::env::temp_dir()
                .join(format!("thylacine-folders-{name}-{}", std::process::id()));
            fs::create_dir(&d).unwrap();
            Dir(d)
        }
        fn file(&self) -> PathBuf {
            self.0.join("folders")
        }
        fn again(&self) -> Vec<(String, String, bool)> {
            said(&Folders::new(Vec::new(), Some(self.file())).unwrap())
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    fn said(f: &Folders) -> Vec<(String, String, bool)> {
        let of = |s: Share| (s.name, s.path.to_str().unwrap().to_string(), s.read_only);
        f.list().into_iter().map(of).collect()
    }

    fn one(name: &str, path: &str, read_only: bool) -> (String, String, bool) {
        (name.into(), path.into(), read_only)
    }

    #[test]
    fn what_a_person_shares_is_there_the_next_time() {
        let d = Dir::new("next");
        let f = Folders::new(Vec::new(), Some(d.file())).unwrap();
        assert!(said(&f).is_empty() && !d.file().exists());
        f.share(Path::new("/Users/me/work")).unwrap();
        f.share(Path::new("/Users/me/Documents")).unwrap();
        f.share(Path::new("/Volumes/stick/work")).unwrap();
        f.set_read_only("Documents", true).unwrap();
        let all = [
            one("Documents", "/Users/me/Documents", true),
            one("work", "/Users/me/work", false),
            one("work-2", "/Volumes/stick/work", false),
        ];
        assert_eq!(said(&f), all);
        assert_eq!(d.again(), all);
        f.stop("work").unwrap();
        assert_eq!(d.again(), [all[0].clone(), all[2].clone()]);
        // The name is free again.
        f.share(Path::new("/Users/me/work")).unwrap();
        assert_eq!(d.again(), all);
        let twice = f.share(Path::new("/Users/me/work")).unwrap_err();
        assert!(twice.contains("“work”"), "{twice}");
        assert_eq!(said(&f).len(), 3);
    }

    #[test]
    fn a_folders_name_is_one_name_and_its_path_comes_back_as_it_was() {
        let d = Dir::new("names");
        let f = Folders::new(Vec::new(), Some(d.file())).unwrap();
        for path in ["/a=b", "/x:ro", "/", "/with space", "/žába"] {
            f.share(Path::new(path)).unwrap();
        }
        f.set_read_only("žába", true).unwrap();
        let names: Vec<String> = f.list().into_iter().map(|s| s.name).collect();
        assert_eq!(names, ["-", "a-b", "with space", "x:ro", "žába"]);
        let paths = |f: &Folders| -> Vec<(PathBuf, bool)> {
            f.list()
                .into_iter()
                .map(|s| (s.path, s.read_only))
                .collect()
        };
        let next = Folders::new(Vec::new(), Some(d.file())).unwrap();
        assert_eq!(paths(&next), paths(&f));
        // A line's end in a path would be another line. It is shared for now, and that is said.
        let e = f.share(Path::new("/two\nlines")).unwrap_err();
        assert!(e.contains("remembered"), "{e}");
        assert_eq!(f.list().len(), 6);
        assert_eq!(d.again().len(), 5);
        // It is in nobody's way: what is stopped after it does not come back.
        f.stop("a-b").unwrap();
        assert_eq!(f.list().len(), 5);
        assert_eq!(d.again().len(), 4);
    }

    #[test]
    fn a_runs_own_are_not_kept_and_a_line_that_is_wrong_costs_that_line() {
        let d = Dir::new("given");
        fs::write(
            d.file(),
            "kept=/kept:ro\nno folder\n\nkept=/twice\nlast=/last\n",
        )
        .unwrap();
        let given = vec![Share::parse("given=/given").unwrap()];
        let f = Folders::new(given, Some(d.file())).unwrap();
        let all = [
            one("given", "/given", false),
            one("kept", "/kept", true),
            one("last", "/last", false),
        ];
        assert_eq!(said(&f), all);
        f.share(Path::new("/new")).unwrap();
        f.stop("last").unwrap();
        assert_eq!(
            d.again(),
            [one("kept", "/kept", true), one("new", "/new", false)]
        );
        // The person's own, though it has the name one of the run's had.
        f.stop("given").unwrap();
        f.share(Path::new("/mine/given")).unwrap();
        assert_eq!(d.again()[0], one("given", "/mine/given", false));
        // Without a file there is nothing to keep them in, and nothing is wrong.
        let f = Folders::new(Vec::new(), None).unwrap();
        f.share(Path::new("/new")).unwrap();
    }
}
