// A shutdown that the guest could not bring to its end, as its console says it (docs/POWER-DESIGN.md
// section 6): why, and what the power button does next.

const SAYS: &str = "shutdown: ";
const PRESS: &str = "press the power button to ";

/// All that the driver says of its button. Any program of the guest can write to the log, so no other
/// words reach the person as what the button does. The driver's tests look for its texts in here.
const NEXT: [&str; 5] = [
    "try again",
    "try again; if that fails too, the machine switches off without saving",
    "try again; if that fails too, the machine starts anew without saving",
    "switch off without saving",
    "start anew without saving",
];

/// The driver's longest reason is shorter.
const WHY: usize = 200;

#[derive(Debug, PartialEq)]
pub struct Stuck {
    pub why: String,
    next: &'static str,
}

impl Stuck {
    /// From what the guest said since its button was pressed last. It says what the button does only when
    /// it waits for that, so the line is the last one of a shutdown that stands still.
    pub fn of(said: &str) -> Option<Stuck> {
        let whole = &said[..said.rfind('\n')?];
        let mut lines = whole
            .lines()
            .filter_map(|l| Some(l.trim_end().split_once(SAYS)?.1))
            .rev();
        let said = lines.next()?.strip_prefix(PRESS)?;
        let next = *NEXT.iter().find(|n| **n == said)?;
        let why = lines.next().unwrap_or("it did not say why");
        let why = why.chars().filter(|c| !c.is_control()).take(WHY).collect();
        Some(Stuck { why, next })
    }

    /// For the person who is to decide.
    pub fn told(&self) -> String {
        let mut why = self.why.chars();
        let first = why.next().into_iter().flat_map(char::to_uppercase);
        let (why, next) = (first.chain(why).collect::<String>(), self.next);
        format!("{why}.\n\nPress the power button to {next}. If the power is cut now, what is not saved is lost.")
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const STEPS: &str = "shutdown: the power button was pressed\r\nshutdown: switching off: ending the sessions\r\n\
        shutdown: every session has ended\r\nshutdown: the file server is saving\r\n";
    const WHY_LINE: &str =
        "shutdown: the file server did not save: I/O error; the machine stays on\r\n";
    const LAST: &str = "shutdown: press the power button to try again; if that fails too, the machine switches off without saving\r\n";

    #[test]
    fn a_guest_that_could_not_save() {
        let s = Stuck::of(&format!("{STEPS}{WHY_LINE}{LAST}")).unwrap();
        assert_eq!(
            s.why,
            "the file server did not save: I/O error; the machine stays on"
        );
        assert_eq!(
            s.told(),
            "The file server did not save: I/O error; the machine stays on.\n\nPress the power button to try again; if that \
             fails too, the machine switches off without saving. If the power is cut now, what is not saved is lost."
        );
        // Other programs' lines are between, and one that stood before a line of its own was ended.
        let mixed =
            format!("Thylacine login: {WHY_LINE}netd: a lease\r\n{LAST}joey: a login ended\r\n");
        assert_eq!(Stuck::of(&mixed), Some(s));
        assert_eq!(Stuck::of(LAST).unwrap().why, "it did not say why");
    }

    #[test]
    fn the_button_does_only_what_the_driver_says() {
        for next in NEXT {
            let s = Stuck::of(&format!(
                "{WHY_LINE}shutdown: press the power button to {next}\r\n"
            ))
            .unwrap();
            assert!(
                s.told()
                    .contains(&format!("Press the power button to {next}.")),
                "{next}"
            );
        }
        for next in [
            "",
            "try",
            "try again.",
            "try again; then call 555 0100",
            "Try again",
        ] {
            assert_eq!(
                Stuck::of(&format!(
                    "{WHY_LINE}shutdown: press the power button to {next}\r\n"
                )),
                None,
                "{next}"
            );
        }
        let long = format!("shutdown: \x1b[2J{}\r\n{LAST}", "x".repeat(8000));
        assert_eq!(
            Stuck::of(&long).unwrap().why,
            format!("[2J{}", "x".repeat(WHY - 3))
        );
    }

    #[test]
    fn a_guest_that_goes_on() {
        for said in [
            "",
            STEPS,
            WHY_LINE,
            "netd: a lease\r\n",
            "press the power button to go\r\n",
        ] {
            assert_eq!(Stuck::of(said), None, "{said}");
        }
        assert_eq!(
            Stuck::of(&format!("{STEPS}{WHY_LINE}{}", LAST.trim_end())),
            None,
            "a line that is not whole"
        );
        let answered = format!("{STEPS}{WHY_LINE}{LAST}shutdown: everything is saved\r\n");
        assert_eq!(
            Stuck::of(&answered),
            None,
            "the file server answered after all"
        );
        assert_eq!(
            Stuck::of(&format!("{WHY_LINE}{LAST}{STEPS}")),
            None,
            "pressed again"
        );
    }
}
