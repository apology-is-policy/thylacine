//! A clearance made out to a child of the caller, by name (CORVUS-DESIGN.md 5.7). The child was
//! born without a root and cannot ask. What the parent may have is decided as it is for the
//! parent itself; this is the rest: whom the grant is made out to, or why there is none.

pub const VERB_CLEARANCE_ACTIVATE_CHILD: u8 = 22;

/// The kernel's answer for a pid that is no living child of the caller.
const NO_SUCH_CHILD: i64 = -3;

/// What the kernel says of the child.
pub struct Child {
    pub pid: u32,
    pub stripes: u64,
    pub principal: u32,
    pub alive: bool,
}

#[derive(Debug, PartialEq, Eq)]
pub enum Refused {
    /// No such child: nobody's pid, somebody else's, or one that has ended.
    NotFound,
    /// A child, but not for this level, or not this user's.
    Denied,
    /// The kernel gave no answer that a grant could be made out to.
    Failed,
}

/// `child_pid u32 LE`, then what verb 18 carries. None for a number that no process can have.
pub fn parse(payload: &[u8]) -> Option<(u32, &[u8])> {
    let (pid, rest) = payload.split_first_chunk::<4>()?;
    match u32::from_le_bytes(*pid) {
        pid @ 1..=0x7FFF_FFFF => Some((pid, rest)),
        _ => None,
    }
}

/// Why the kernel took no grant for a child it had just told of: `answer` is what it says when
/// it is asked for the child again. A grant waits in its target, so none is taken for one that
/// has ended meanwhile.
pub fn not_granted(answer: i64) -> Refused {
    if answer == NO_SUCH_CHILD { Refused::NotFound } else { Refused::Failed }
}

/// The stripes to make the grant out to. `user` is the principal that the clearance was
/// decided for, `parent` the caller's own stripes, `answer` and `child` what the kernel
/// said when it was asked for `asked`.
pub fn target(to_child: bool, user: u32, parent: u64, asked: u32, answer: i64, child: &Child) -> Result<u64, Refused> {
    if !to_child {
        return Err(Refused::Denied);
    }
    match answer {
        0 => {}
        NO_SUCH_CHILD => return Err(Refused::NotFound),
        _ => return Err(Refused::Failed),
    }
    if !child.alive || child.pid != asked || child.stripes == 0 || child.stripes == parent {
        return Err(Refused::Failed);
    }
    if child.principal != user {
        return Err(Refused::Denied);
    }
    Ok(child.stripes)
}

#[cfg(test)]
mod tests {
    use super::*;

    const USER: u32 = 1000;
    const PARENT: u64 = 71;

    fn child() -> Child {
        Child { pid: 42, stripes: 72, principal: USER, alive: true }
    }

    #[test]
    fn the_pid_stands_before_what_the_caller_asks_for_itself() {
        assert_eq!(parse(&[42, 1, 0, 0, 3, b'j', b'i', b't']), Some((298, &[3, b'j', b'i', b't'][..])));
        assert_eq!(parse(&[0xFF, 0xFF, 0xFF, 0x7F]), Some((i32::MAX as u32, &[][..])));
        for nobody in [0, 1 << 31, u32::MAX] {
            let mut p = nobody.to_le_bytes().to_vec();
            p.extend([3, b'j', b'i', b't']);
            assert_eq!(parse(&p), None, "{nobody}");
        }
        assert_eq!(parse(&[42, 0, 0]), None);
        assert_eq!(parse(&[]), None);
    }

    #[test]
    fn a_child_of_the_same_user_is_what_the_grant_is_made_out_to() {
        assert_eq!(target(true, USER, PARENT, 42, 0, &child()), Ok(72));
    }

    #[test]
    fn a_level_that_is_not_for_children_goes_to_none() {
        assert_eq!(target(false, USER, PARENT, 42, 0, &child()), Err(Refused::Denied));
        // Said of the level alone, so it says nothing about the pid.
        assert_eq!(target(false, USER, PARENT, 42, NO_SUCH_CHILD, &child()), Err(Refused::Denied));
    }

    #[test]
    fn no_child_is_told_from_no_answer() {
        assert_eq!(target(true, USER, PARENT, 42, -3, &child()), Err(Refused::NotFound));
        for answer in [-9, -14, -22, -1, 1, i64::MIN] {
            assert_eq!(target(true, USER, PARENT, 42, answer, &child()), Err(Refused::Failed), "{answer}");
        }
    }

    #[test]
    fn a_child_that_ended_before_its_grant_is_no_child() {
        assert_eq!(not_granted(-3), Refused::NotFound);
        for answer in [0, -1, -9, -13, -14, -22] {
            assert_eq!(not_granted(answer), Refused::Failed, "{answer}");
        }
    }

    #[test]
    fn another_user_s_child_gets_nothing_on_this_user_s_word() {
        assert_eq!(target(true, USER, PARENT, 42, 0, &Child { principal: 1001, ..child() }), Err(Refused::Denied));
        assert_eq!(target(true, USER, PARENT, 42, 0, &Child { principal: 0, ..child() }), Err(Refused::Denied));
    }

    #[test]
    fn a_record_that_names_no_living_child_makes_no_grant() {
        for wrong in [
            Child { alive: false, ..child() },
            Child { pid: 43, ..child() },
            Child { stripes: 0, ..child() },
            Child { stripes: PARENT, ..child() },
        ] {
            assert_eq!(target(true, USER, PARENT, 42, 0, &wrong), Err(Refused::Failed));
        }
    }
}
