//! The calls of `nora::save`, made of the system's files.

use alloc::format;
use alloc::string::String;
use libthyla_rs::err;
use libthyla_rs::fs::{self, File, Metadata, OpenOptions};
use libthyla_rs::identity;
use libthyla_rs::io::{slurp_capped, Write};
use nora::save::{Digest, Error, Files, Found, Kind, Real, Sight, Stamp, There};

pub struct Disk;

/// EDQUOT.
const NO_QUOTA: err::Error = err::Error::Other(122);

fn said(e: err::Error) -> Error {
    use err::Error as E;
    let kind = match e {
        E::NotFound => Kind::Absent,
        E::Exists => Kind::Exists,
        E::Unsupported | E::NotImplemented => Kind::Unknown,
        E::NoSpace | NO_QUOTA => Kind::Full,
        E::PermissionDenied
        | E::ReadOnlyFilesystem
        | E::IsADirectory
        | E::NotADirectory
        | E::SymlinkLoop
        | E::NameTooLong => Kind::Refused,
        _ => Kind::Other,
    };
    Error {
        kind,
        text: format!("{}", e),
    }
}

fn stamp_of(m: &Metadata) -> Stamp {
    Stamp {
        dev: m.dev(),
        path: m.qid_path(),
        vers: m.qid_vers(),
        len: m.len(),
        mtime: m.mtime_sec(),
    }
}

/// The stamp of an open file. None: its server does not say, or not now.
pub fn stamp(f: &File) -> Option<Stamp> {
    f.metadata().ok().map(|m| stamp_of(&m))
}

fn digest(f: Result<File, err::Error>) -> Option<Digest> {
    let bytes = slurp_capped(&mut f.ok()?, crate::MAX_FILE).ok()?;
    Some(Digest::of(&bytes))
}

/// The name of what is at `path` with no link in it, if that name leads there still.
fn named(path: &str) -> Result<Option<String>, err::Error> {
    let f = File::open_with_opath(path)?;
    let Some(name) = f.reached_by() else {
        return Ok(None);
    };
    let same = stamp(&f).zip(fs::metadata(&*name).ok().map(|m| stamp_of(&m)));
    Ok(same.filter(|(a, b)| a.same_file(b)).map(|_| name))
}

/// The name of `path` itself, whether or not it leads anywhere: that of its directory and its last
/// part.
fn named_itself(path: &str) -> Option<String> {
    let (dir, leaf) = path.split_at(path.rfind('/').map_or(0, |i| i + 1));
    let dir = named(if dir.is_empty() { "." } else { dir }).ok()??;
    Some(format!("{}/{}", dir.trim_end_matches('/'), leaf))
}

impl Sight for Disk {
    fn real(&self, path: &str) -> Option<Real> {
        match named(path) {
            Ok(name) => {
                let own = File::open_link(path).and_then(|f| f.metadata());
                let link = own.is_ok_and(|m| m.is_symlink());
                let link = link.then(|| named_itself(path).unwrap_or_else(|| path.to_string()));
                name.map(|name| Real { name, link })
            }
            Err(err::Error::NotFound) => named_itself(path).map(|name| Real { name, link: None }),
            Err(_) => None,
        }
    }

    fn at(&self, path: &str) -> Option<Stamp> {
        fs::metadata(path).ok().map(|m| stamp_of(&m))
    }

    fn text(&self, path: &str) -> Option<Digest> {
        // To read a pipe can wait for ever, and a device can mean something by it.
        if fs::metadata(path).is_ok_and(|m| !m.is_file()) {
            return None;
        }
        digest(File::open(path))
    }

    fn copy(&self, path: &str) -> Found {
        // The name itself, and before it is opened: a link can lead to what waits for ever. Then the
        // file that is read, since another can have the name by now.
        let own = |f: &File| {
            f.metadata()
                .map(|m| (m.is_file() && m.uid() == identity::uid(), m.mtime_sec()))
        };
        match File::open_link(path).and_then(|f| own(&f)) {
            Ok((true, _)) => {}
            Err(err::Error::NotFound) => return Found::Nothing,
            _ => return Found::Foreign,
        }
        let f = match File::open_nofollow(path) {
            Ok(f) => f,
            Err(_) => return Found::Foreign,
        };
        let mtime = match own(&f) {
            Ok((true, mtime)) => mtime,
            _ => return Found::Foreign,
        };
        match digest(Ok(f)) {
            Some(text) => Found::Own { text, mtime },
            None => Found::Foreign,
        }
    }
}

impl Files for Disk {
    type File = File;

    fn look(&mut self, path: &str) -> Result<There, Error> {
        let there = File::open_with_opath(path).map_err(said)?;
        let plain = match there.metadata() {
            Ok(m) => m.is_file() || m.is_dir(),
            // A copy too many does no harm.
            Err(_) => true,
        };
        if !plain {
            // To open a device can mean something to it.
            let stamp = stamp(&there);
            return Ok(There { stamp, plain });
        }
        let f = OpenOptions::new().write(true).open(path).map_err(said)?;
        let stamp = stamp(&f);
        Ok(There { stamp, plain })
    }

    fn make(&mut self, path: &str, private: bool) -> Result<File, Error> {
        OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(if private { 0o600 } else { 0o644 })
            .open(path)
            .map_err(said)
    }

    fn empty(&mut self, path: &str) -> Result<File, Error> {
        File::create(path).map_err(said)
    }

    fn write(&mut self, f: &mut File, data: &[u8]) -> Result<(), Error> {
        f.write_all(data).map_err(said)
    }

    fn sync(&mut self, f: &mut File) -> Result<(), Error> {
        f.sync_all().map_err(said)
    }

    fn stamp(&mut self, f: &File) -> Option<Stamp> {
        stamp(f)
    }

    fn remove(&mut self, path: &str) -> Result<(), Error> {
        fs::remove_file(path).map_err(said)
    }

    fn settle(&mut self, path: &str) -> Result<(), Error> {
        let dir = match path.rfind('/') {
            Some(0) => "/",
            Some(end) => &path[..end],
            None => ".",
        };
        let dir = File::open_with_opath(dir).map_err(said)?;
        dir.sync_all().map_err(said)
    }
}
