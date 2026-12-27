# q.py <checkout>: the window's test with Q in J's place. ONLY on a Mac that is nobody's: where the app does not take the key, macOS asks whether to log out.
import pathlib, sys
r = pathlib.Path(sys.argv[1])
def sub(f, *ab):
    p = r/f; s = p.read_text()
    for a, b, n in ab:
        assert s.count(a) == n, (f, a, s.count(a)); s = s.replace(a, b)
    p.write_text(s)
sub('macrunner/app/src/view.rs',
    ('wn, None, name, name, false, 0x26)', 'wn, None, name, name, false, if other.is_empty() { 0x26 } else { 0x0c })', 1),
    ('j(NSEventModifierFlags::Shift, ns_string!("J"))', 'j(NSEventModifierFlags::Shift, ns_string!("Q"))', 1),
    ('j(NSEventModifierFlags::Control, ns_string!("j"))', 'j(NSEventModifierFlags::Control, ns_string!("q"))', 1),
    ('akey(NSEventType::KeyUp, 0x26, ', 'akey(NSEventType::KeyUp, 0x0c, ', 1))
sub('macrunner/app/test/headless.sh', ("want+='j down;j up;'", "want+='q down;q up;'", 1))
