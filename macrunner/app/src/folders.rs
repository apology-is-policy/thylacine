// The folders a person shares with the guest (docs/MAC-RUNNER.md 4.4), as the menu has them: each gets a
// name of its own for /mnt/mac/folders, and those the person chose are kept for the next run, in a file
// beside their system. It has a line for each: the volume the folder was on (`-` if it has no UUID), a
// space, and the folder as --share takes it.
use std::cell::{Cell, RefCell};
use std::fs;
use std::io::{self, ErrorKind, Write};
use std::path::{Path, PathBuf};
use std::sync::Arc;

use crate::flush;
use crate::interop::{chosen, Share, Shares, Volume};

pub struct Folders {
    shares: Arc<Shares>,
    /// Where they are kept, if they are.
    file: Option<PathBuf>,
    /// Those that are this run's alone (--share).
    given: Vec<Share>,
    /// Lines of the file that this run could not take. They are the person's, and go back as they were.
    aside: RefCell<Vec<String>>,
    /// The file has not what the menu has.
    owed: Cell<bool>,
    /// And it still shares something that the person has taken back.
    stale: Cell<bool>,
}

fn line(s: &Share) -> Result<String, String> {
    let volume = match &s.volume {
        Some(v) => v.iter().map(|b| format!("{b:02x}")).collect(),
        None => String::from("-"),
    };
    Ok(format!("{volume} {}", s.argument()?))
}

fn volume(word: &str) -> Option<Volume> {
    let mut v = [0; 16];
    if word.len() != 32 || !word.is_ascii() {
        return None;
    }
    for (i, b) in v.iter_mut().enumerate() {
        *b = u8::from_str_radix(&word[2 * i..2 * i + 2], 16).ok()?;
    }
    Some(v)
}

fn parse(line: &str) -> Result<Share, String> {
    let (volume, share) = match line.split_once(' ') {
        Some(("-", share)) => (None, share),
        Some((word, share)) if volume(word).is_some() => (volume(word), share),
        _ => return Err(format!("no volume and folder: {line}")),
    };
    Ok(Share {
        volume,
        ..Share::parse(share)?
    })
}

// As the person means it now. Of a folder that is not there yet the part of the path that is, is looked
// at now: no link is followed later.
fn now(share: Share) -> Share {
    if let Ok((path, volume)) = chosen(&share.path) {
        return Share {
            path,
            volume,
            ..share
        };
    }
    let there = |up: &Path| Some((up.canonicalize().ok()?, share.path.strip_prefix(up).ok()?));
    let path = match share.path.ancestors().find_map(there) {
        // It is there and cannot be opened: perhaps later, when the person has allowed it.
        Some((up, rest)) if rest == Path::new("") => up,
        Some((up, rest)) => up.join(rest),
        None => share.path,
    };
    Share { path, ..share }
}

impl Folders {
    /// `file` is where they are kept, and `own` the app's own directory as the app was given it.
    pub fn new(
        given: Vec<Share>,
        file: Option<PathBuf>,
        own: Option<&Path>,
    ) -> Result<Folders, String> {
        let given: Vec<Share> = given.into_iter().map(now).collect();
        let shares = Shares::new(given.clone(), own)?;
        let mut aside = Vec::new();
        if let Some(file) = &file {
            let at = |e: &dyn std::fmt::Display| format!("{}: {e}", file.display());
            let kept = match fs::read_to_string(file) {
                Err(e) if e.kind() == ErrorKind::NotFound => String::new(),
                read => read.map_err(|e| at(&e))?,
            };
            for line in kept.split('\n').filter(|l| !l.is_empty()) {
                // The rest are still theirs.
                if let Err(e) = parse(line).and_then(|s| shares.add(s)) {
                    eprintln!("thylacine-mac: {}", at(&e));
                    aside.push(line.to_string());
                }
            }
        }
        Ok(Folders {
            shares: Arc::new(shares),
            file,
            given,
            aside: RefCell::new(aside),
            owed: Cell::new(false),
            stale: Cell::new(false),
        })
    }

    /// Whether each line of the list was taken: what to say to the person of those that were not.
    pub fn all_taken(&self) -> Result<(), String> {
        let aside = self.aside.borrow();
        if aside.is_empty() {
            return Ok(());
        }
        let file = self.file.as_deref().unwrap_or(Path::new(""));
        Err(format!(
            "Not every folder on the list could be shared. These lines of “{}” are left as they are:\n\n{}",
            file.display(),
            aside.join("\n")
        ))
    }

    pub fn shares(&self) -> Arc<Shares> {
        self.shares.clone()
    }

    pub fn list(&self) -> Vec<Share> {
        self.shares.list()
    }

    /// Share the folder, for the guest to read and change, under its own name or the first free one like it.
    pub fn share(&self, path: &Path) -> Result<(), String> {
        let (path, volume) =
            chosen(path).map_err(|e| format!("“{}” cannot be shared: {e}.", path.display()))?;
        if self.shares.bars(&path) {
            return Err("Thylacine keeps its own system in this folder. It cannot be shared.".into());
        }
        let list = self.list();
        if let Some(s) = list.iter().find(|s| s.path == path) {
            return Err(format!("This folder is shared already, as “{}”.", s.name));
        }
        let own = path.file_name().unwrap_or(path.as_os_str());
        // In the guest it is one name in a path, and in the file it ends at the first `=`.
        let own = own
            .to_string_lossy()
            .replace(|c: char| c == '/' || c == '=' || c.is_control(), "-");
        let aside = self.aside.borrow();
        let aside: Vec<Share> = aside.iter().filter_map(|l| parse(l).ok()).collect();
        let taken = |name: &str| list.iter().chain(&aside).any(|s| s.name == name);
        let mut name = own.clone();
        let mut n = 2;
        while taken(&name) {
            name = format!("{own}-{n}");
            n += 1;
        }
        let share = Share {
            name,
            path,
            read_only: false,
            volume,
        };
        let line = share.argument();
        self.shares.add(share)?;
        self.keep(false)?;
        line.map(|_| ())
    }

    pub fn set_read_only(&self, name: &str, read_only: bool) -> Result<(), String> {
        self.shares.set_read_only(name, read_only);
        self.keep(read_only)
    }

    pub fn stop(&self, name: &str) -> Result<(), String> {
        self.shares.stop(name);
        self.keep(true)
    }

    /// The app ends: what could not be written before is tried once more.
    pub fn end(&self) {
        if self.owed.get() {
            if let Err(why) = self.keep(false) {
                eprintln!("thylacine-mac: {why}");
            }
        }
    }

    // The list on the screen is right whatever becomes of the file. With `less` the person has taken
    // something back, and the old file would give it to the guest again.
    fn keep(&self, less: bool) -> Result<(), String> {
        let Some(file) = &self.file else {
            return Ok(());
        };
        let given = |s: &Share| {
            self.given
                .iter()
                .any(|g| (&g.name, &g.path) == (&s.name, &s.path))
        };
        // One that is no line of text was said to be so when it was shared. The rest are kept without it.
        let list = self.list();
        let of_list = list.iter().filter(|s| !given(s)).flat_map(line);
        let lines: String = of_list
            .chain(self.aside.borrow().iter().cloned())
            .map(|l| l + "\n")
            .collect();
        // It is the whole list, so a write that succeeds makes up for each that failed.
        let less = less || self.stale.get();
        let written = write(file, &lines);
        self.owed.set(written.is_err());
        self.stale.set(false);
        let why = match written {
            Err(e) => format!("{}: {e}", file.display()),
            // The new list has the old one's place. Only a loss of power can bring that back.
            Ok(()) => {
                return sync_dir(file).map_err(|e| {
                    self.owed.set(true);
                    format!("This holds, but the list of shared folders may be lost if this Mac loses power: {}: {e}", file.display())
                })
            }
        };
        if !less {
            return Err(format!("The shared folders will not be remembered: {why}"));
        }
        match fs::remove_file(file) {
            Err(e) if e.kind() != ErrorKind::NotFound => {
                self.stale.set(true);
                Err(format!(
                    "This holds until Thylacine ends. The list of shared folders cannot be changed, and what it says is shared again the next time Thylacine starts: {why}"
                ))
            }
            _ => {
                // The list is gone either way.
                sync_dir(file).ok();
                Err(format!(
                    "This holds, but the list of shared folders cannot be saved. Unless that is possible later, no folder is shared the next time Thylacine starts: {why}"
                ))
            }
        }
    }
}

fn sync_dir(file: &Path) -> io::Result<()> {
    flush::file(&fs::File::open(file.parent().unwrap_or(Path::new("/")))?)
}

fn write(file: &Path, lines: &str) -> io::Result<()> {
    let new = file.with_extension("new");
    let mut f = fs::File::create(&new)?;
    f.write_all(lines.as_bytes())?;
    flush::file(&f)?;
    fs::rename(&new, file)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::{symlink, PermissionsExt};

    // `home` has the file, and `mac` the folders that are shared.
    struct Dir(PathBuf);
    impl Dir {
        fn new(name: &str) -> Dir {
            let d = std::env::temp_dir()
                .join(format!("thylacine-folders-{name}-{}", std::process::id()));
            fs::create_dir_all(d.join("home")).unwrap();
            Dir(d.canonicalize().unwrap())
        }
        fn file(&self) -> PathBuf {
            self.0.join("home/folders")
        }
        fn mac(&self, path: &str) -> PathBuf {
            let d = self.0.join("mac").join(path);
            fs::create_dir_all(&d).unwrap();
            d
        }
        fn given(&self, name: &str) -> Share {
            Share::parse(&format!("{name}={}", self.mac(name).display())).unwrap()
        }
        fn folders(&self) -> Folders {
            self.with(Vec::new())
        }
        fn with(&self, given: Vec<Share>) -> Folders {
            Folders::new(given, Some(self.file()), self.file().parent()).unwrap()
        }
        fn said(&self, f: &Folders) -> Vec<(String, String, bool)> {
            let mac = self.0.join("mac");
            let of = |s: Share| {
                let path = s.path.strip_prefix(&mac).unwrap_or(&s.path);
                (s.name, path.to_str().unwrap().to_string(), s.read_only)
            };
            f.list().into_iter().map(of).collect()
        }
        fn again(&self) -> Vec<(String, String, bool)> {
            self.said(&self.folders())
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    fn one(name: &str, path: &str, read_only: bool) -> (String, String, bool) {
        (name.into(), path.into(), read_only)
    }

    #[test]
    fn what_a_person_shares_is_there_the_next_time() {
        let d = Dir::new("next");
        let f = d.folders();
        assert!(d.said(&f).is_empty() && !d.file().exists());
        f.share(&d.mac("me/work")).unwrap();
        f.share(&d.mac("me/Documents")).unwrap();
        f.share(&d.mac("stick/work")).unwrap();
        f.set_read_only("Documents", true).unwrap();
        let all = [
            one("Documents", "me/Documents", true),
            one("work", "me/work", false),
            one("work-2", "stick/work", false),
        ];
        assert_eq!(d.said(&f), all);
        assert_eq!(d.again(), all);
        assert!(d.folders().list().iter().all(|s| s.volume.is_some()));
        f.stop("work").unwrap();
        assert_eq!(d.again(), [all[0].clone(), all[2].clone()]);
        // The name is free again.
        f.share(&d.mac("me/work")).unwrap();
        assert_eq!(d.again(), all);
        let twice = f.share(&d.mac("me/work")).unwrap_err();
        assert!(twice.contains("“work”"), "{twice}");
        // By another way to the same folder it is the same folder.
        symlink(d.mac("me"), d.0.join("mac/way")).unwrap();
        let twice = f.share(&d.0.join("mac/way/work")).unwrap_err();
        assert!(twice.contains("“work”"), "{twice}");
        assert!(f.share(&d.0.join("mac/nothing")).is_err());
        assert_eq!(f.list().len(), 3);
    }

    #[test]
    fn a_folders_name_is_one_name_and_its_path_comes_back_as_it_was() {
        let d = Dir::new("names");
        let f = d.folders();
        for path in ["a=b", "x:ro", "with space", "žába"] {
            f.share(&d.mac(path)).unwrap();
        }
        f.share(Path::new("/")).unwrap();
        f.set_read_only("žába", true).unwrap();
        let names: Vec<String> = f.list().into_iter().map(|s| s.name).collect();
        assert_eq!(names, ["-", "a-b", "with space", "x:ro", "žába"]);
        assert_eq!(d.again(), d.said(&f));
        // A line's end in a path would be another line, and a carriage return before it no part of the
        // path. Such a folder is shared for now, and that is said.
        for (path, name) in [("two\nlines", "two-lines"), ("work\r", "work-")] {
            let e = f.share(&d.mac(path)).unwrap_err();
            assert!(e.contains("remembered"), "{e}");
            assert!(f.list().iter().any(|s| s.name == name));
        }
        assert_eq!(f.list().len(), 7);
        assert_eq!(d.again().len(), 5);
        // It is in nobody's way: what is stopped after it does not come back.
        f.stop("a-b").unwrap();
        assert_eq!(f.list().len(), 6);
        assert_eq!(d.again().len(), 4);
    }

    #[test]
    fn a_runs_own_are_not_kept_and_a_line_that_is_not_taken_stays() {
        let d = Dir::new("given");
        let at = |p: &str| d.mac(p).display().to_string();
        let work = format!("- work={}:ro", at("mine"));
        let lines = [
            format!("- kept={}:ro", at("kept")),
            "no folder".into(),
            work.clone(),
            format!("- last={}", at("last")),
        ];
        fs::write(d.file(), lines.join("\n") + "\n\n").unwrap();
        // This run's `work` has the name of one that the person keeps.
        let given = vec![d.given("given"), d.given("work")];
        let f = d.with(given);
        let all = [
            one("given", "given", false),
            one("kept", "kept", true),
            one("last", "last", false),
            one("work", "work", false),
        ];
        assert_eq!(d.said(&f), all);
        f.share(&d.mac("new")).unwrap();
        f.stop("last").unwrap();
        let file = fs::read_to_string(d.file()).unwrap();
        assert!(file.contains(&work) && file.contains("no folder\n"), "{file}");
        let next = [
            one("kept", "kept", true),
            one("new", "new", false),
            one("work", "mine", true),
        ];
        assert_eq!(d.again(), next);
        // The person's own, though it has the name one of the run's had. The name that is kept is not free.
        f.stop("given").unwrap();
        f.stop("work").unwrap();
        f.share(&d.mac("mine/given")).unwrap();
        f.share(&d.mac("mine/work")).unwrap();
        assert_eq!(d.again()[0], one("given", "mine/given", false));
        assert_eq!(d.again().last().unwrap(), &one("work-2", "mine/work", false));
        // Without a file there is nothing to keep them in, and nothing is wrong.
        let f = Folders::new(Vec::new(), None, None).unwrap();
        f.share(&d.mac("new")).unwrap();
    }

    #[test]
    fn what_is_taken_back_does_not_return_when_the_list_cannot_be_written() {
        let d = Dir::new("owed");
        let f = d.folders();
        f.share(&d.mac("a")).unwrap();
        f.share(&d.mac("b")).unwrap();
        // The new list has no place to be written in.
        let new = d.file().with_extension("new");
        fs::create_dir(&new).unwrap();
        let e = f.share(&d.mac("c")).unwrap_err();
        assert!(e.contains("will not be remembered"), "{e}");
        assert_eq!(d.again().len(), 2, "the old list takes nothing back");
        let e = f.stop("a").unwrap_err();
        assert!(e.contains("no folder is shared the next time"), "{e}");
        assert!(d.again().is_empty());
        fs::remove_dir(&new).unwrap();
        // The end of the app writes what is owed, whole.
        f.end();
        let left = [one("b", "b", false), one("c", "c", false)];
        assert_eq!(d.again(), left);
        // And where not even the old one can go, that is what is said.
        fs::create_dir(&new).unwrap();
        let home = d.0.join("home");
        let mode = |m| fs::set_permissions(&home, fs::Permissions::from_mode(m)).unwrap();
        mode(0o500);
        let e = f.set_read_only("b", true).unwrap_err();
        mode(0o700);
        assert!(e.contains("is shared again the next time"), "{e}");
        assert!(d.again().contains(&left[0]), "it is");
        // Until something can be written or removed, whatever that is for.
        let e = f.share(&d.mac("e")).unwrap_err();
        assert!(e.contains("no folder is shared the next time"), "{e}");
        assert!(d.again().is_empty());
    }

    #[test]
    fn a_list_that_is_in_its_place_is_not_removed() {
        let d = Dir::new("placed");
        let f = d.folders();
        for name in ["a", "b", "c"] {
            f.share(&d.mac(name)).unwrap();
        }
        // The new list can be made and take the old one's place, and the directory cannot be flushed.
        let home = d.0.join("home");
        let mode = |m| fs::set_permissions(&home, fs::Permissions::from_mode(m)).unwrap();
        mode(0o300);
        let e = f.stop("a").unwrap_err();
        mode(0o700);
        assert!(e.contains("loses power"), "{e}");
        let left = [one("b", "b", false), one("c", "c", false)];
        assert_eq!(d.again(), left);
        // It is tried once more at the end.
        fs::remove_file(d.file()).unwrap();
        f.end();
        assert_eq!(d.again(), left);
    }

    #[test]
    fn a_line_that_is_not_understood_is_told_and_kept() {
        let d = Dir::new("damaged");
        let at = |p: &str| d.mac(p).display().to_string();
        // A digit is missing in the volume: any stick could pass for that one.
        let bad = [
            format!("{} stick={}", "0a".repeat(15) + "0", at("stick")),
            format!("bare={}", at("bare")),
            String::from("no folder"),
        ];
        let file = |good: &str| format!("{good}\n{}\n", bad.join("\n"));
        fs::write(d.file(), file(&format!("- work={}", at("work")))).unwrap();
        let f = d.folders();
        assert_eq!(d.said(&f), [one("work", "work", false)]);
        let e = f.all_taken().unwrap_err();
        assert!(e.ends_with(&format!("\n\n{}", bad.join("\n"))), "{e}");
        // They go back as they were.
        f.set_read_only("work", true).unwrap();
        let now = fs::read_to_string(d.file()).unwrap();
        assert_eq!(now, file(&format!("- work={}:ro", at("work"))));
    }

    #[test]
    fn a_folder_that_is_not_there_yet_is_where_the_path_leads_now() {
        let d = Dir::new("later");
        symlink(d.mac("real"), d.0.join("way")).unwrap();
        let given = |p: &str| Share::parse(&format!("x={}", d.0.join(p).display())).unwrap();
        let f = d.with(vec![given("way/later/deep")]);
        assert_eq!(f.list()[0].path, d.0.join("mac/real/later/deep"));
        let f = d.with(vec![given("mac/real")]);
        assert_eq!(f.list()[0].path, d.0.join("mac/real"));
        // Nor is a link followed later to one that is there and may not be opened yet.
        let may =
            |mode| fs::set_permissions(d.mac("real"), fs::Permissions::from_mode(mode)).unwrap();
        may(0);
        let f = d.with(vec![given("way")]);
        may(0o700);
        assert_eq!(f.list()[0].path, d.0.join("mac/real"));
    }

    #[test]
    fn the_apps_own_directory_is_not_shared() {
        let d = Dir::new("own");
        let f = d.folders();
        for own in [d.0.join("home"), d.0.join("home/system")] {
            fs::create_dir_all(&own).unwrap();
            let e = f.share(&own).unwrap_err();
            assert!(e.contains("its own system"), "{e}");
        }
        f.share(&d.0).unwrap();
        assert_eq!(f.list().len(), 1);
    }
}
