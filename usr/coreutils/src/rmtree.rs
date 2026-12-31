// Removing a tree by descriptor, for rm -r and mv. Each entry is opened
// relative to its directory's handle without following a final link, and its
// kind and identity are read from that handle; a directory's entries are read
// from a reading open of it by name from the same parent, which must still be
// the directory examined, and removed relative to its handle. So a link swapped
// into the tree mid-walk cannot steer the walk out of it, as a path walked
// again from the top could. The listing is not opened as "." from the
// directory's own handle: that asks search permission of the directory, and
// reading its names asks only read (POSIX: an empty 0600 directory is its
// owner's to remove), and one it may not read is removed first, as Plan 9's rm
// removes. The listing is opened before its identity is checked, so where a
// final link is followed (an operand written with a trailing slash), one
// swapped in is opened before it is refused. The unlink itself still names the
// entry (there is no unlink by identity): an entry replaced between its check
// and its unlink is the one removed, and a directory replaced so only if it is
// empty. mv removes only what it copied, each file as it was copied (its qid
// version too), so a file written since, or a new one given a removed one's
// number, is left. A failure is said with the entry's own path and the walk
// goes on, as POSIX rm and Plan 9's do. Recursion depth follows the tree's
// depth.

use core::cell::RefCell;
use core::fmt::Write;
use alloc::string::String;
use alloc::vec::Vec;

use libthyla_rs::err::Error;
use libthyla_rs::fs::{File, ReadDir};
use libthyla_rs::io::OutSink;
use crate::{complain, ui::named};
use libthyla_rs::{T_ONOFOLLOW, T_OPATH, T_OREAD};

use crate::copy::{id_of, join, ver_of, Id, Ver};

/// How a removal reports, and what it may remove.
pub struct Rm<'a> {
    pub tool: &'static str,
    /// A directory's contents go too; without it a directory is refused.
    pub recursive: bool,
    /// Where each removal is told (`-v`), as in `copy::Opts`.
    pub told: Option<&'a RefCell<OutSink>>,
    /// An entry already gone counts as removed (rm -f; mv).
    pub missing_ok: bool,
    /// Remove only these entries, sorted (mv: what it copied, each file as it
    /// was copied). Anything else -- a file that appeared, or changed since --
    /// is named and left, and with it each directory above it.
    pub only: Option<&'a [Ver]>,
}

impl Rm<'_> {
    /// A failure at `disp`: true for an entry already gone when that is
    /// allowed, else said, and false.
    fn fail(&self, disp: &str, e: Error) -> bool {
        if self.missing_ok && matches!(e, Error::NotFound) {
            return true;
        }
        complain!("{}: cannot remove '{}': {}", self.tool, disp, e);
        false
    }

    fn tell(&self, what: &str, disp: &str) {
        if let Some(told) = self.told {
            let _ = writeln!(told.borrow_mut(), "{} '{}'", what, named(disp));
        }
    }
}

/// Remove the entry `name` of the directory `parent` (a navigation handle), and
/// with `recursive` everything below it; `disp` names it in messages. `follow`
/// follows a final link (an operand written with a trailing slash names a
/// directory, POSIX 4.13), and `expect` is the identity the entry must still
/// have. True when it is gone, false when something was left (each said).
pub fn remove_at(
    parent: &File,
    name: &str,
    disp: &str,
    follow: bool,
    expect: Option<Id>,
    r: &Rm,
) -> bool {
    let omode = if follow {
        T_OPATH
    } else {
        T_OPATH | T_ONOFOLLOW
    };
    let nav = match parent.open_at(name, omode) {
        Ok(f) => f,
        Err(e) => return r.fail(disp, e),
    };
    let m = match nav.metadata() {
        Ok(m) => m,
        Err(e) => return r.fail(disp, e),
    };
    let id = id_of(&m);
    if expect.is_some_and(|x| x != id) {
        complain!(
            "{}: '{}' is no longer the file it was; not removed",
            r.tool, disp
        );
        return false;
    }
    let ver = ver_of(&m);
    if r.only.is_some_and(|set| set.binary_search(&ver).is_err()) {
        complain!(
            "{}: '{}' changed or appeared after the copy; left in place",
            r.tool, disp
        );
        return false;
    }
    if !m.is_dir() {
        if follow {
            return r.fail(disp, Error::NotADirectory);
        }
        return match parent.unlink_at(name, false) {
            Ok(()) => {
                r.tell("removed", disp);
                true
            }
            Err(e) => r.fail(disp, e),
        };
    }
    if !r.recursive {
        return r.fail(disp, Error::IsADirectory);
    }
    let rmode = if follow {
        T_OREAD
    } else {
        T_OREAD | T_ONOFOLLOW
    };
    let listing = match parent.open_at(name, rmode) {
        Ok(f) => f,
        // Its names cannot be read without the read bit, but an empty
        // directory is still removable, so remove first, as Plan 9's rm does.
        Err(Error::PermissionDenied) => {
            return match parent.unlink_at(name, true) {
                Ok(()) => {
                    r.tell("removed directory", disp);
                    true
                }
                Err(_) => r.fail(disp, Error::PermissionDenied),
            };
        }
        Err(e) => return r.fail(disp, e),
    };
    match listing.metadata() {
        Ok(lm) if id_of(&lm) == id => {}
        Ok(_) => {
            complain!(
                "{}: '{}' is no longer the file it was; not removed",
                r.tool, disp
            );
            return false;
        }
        Err(e) => return r.fail(disp, e),
    }
    let names = match names_in(listing) {
        Ok(v) => v,
        Err(e) => return r.fail(disp, e),
    };
    let mut whole = true;
    for n in &names {
        if !remove_at(&nav, n, &join(disp, n), false, None, r) {
            whole = false;
        }
    }
    if !whole {
        return false;
    }
    match parent.unlink_at(name, true) {
        Ok(()) => {
            r.tell("removed directory", disp);
            true
        }
        Err(e) => r.fail(disp, e),
    }
}

/// The names in the directory `listing` reads, "." and ".." left out, read
/// whole before any goes: a server need not keep its listing's place while its
/// entries are removed.
fn names_in(listing: File) -> Result<Vec<String>, Error> {
    let mut v = Vec::new();
    for ent in ReadDir::from_file(listing) {
        let n = ent?.into_file_name();
        if n != "." && n != ".." {
            v.push(n);
        }
    }
    Ok(v)
}
