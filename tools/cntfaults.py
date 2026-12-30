# THROWAWAY: planted faults in the clipboard's version, each built alone by rustc over the app's own libraries. SRC=, DEPS=; <new dir> [check | part=k/n | name ...]
import subprocess, sys, pathlib, shutil, re, glob, os
from concurrent.futures import ThreadPoolExecutor
S = pathlib.Path(os.environ['SRC']).resolve(); D = pathlib.Path(os.environ['DEPS']).resolve()
T, K = 'tree.rs', 'keys.rs'; A, M, B = 'apart.rs', 'snarf.rs', 'board.rs'; TESTS = ['the_version_of_snarf', 'the_count_is_the', 'no_older_than_the_count', 'a_set_is_what_the', 'a_set_that_stands', 'without_a_process', 'what_was_refused', 'a_count', 'nothing_there', 'counts_that_have', 'what_becomes', 'the_folders_do']
F = {'a-walk-says-none': (T, 'Ok((Node::Text(Text::Snarf), self.text_qid(Text::Snarf))),', 'Ok((Node::Text(Text::Snarf), Text::Snarf.qid())),'),
 'a-stat-says-none': (T, '_ => (self.text_qid(Text::Snarf), S_IFREG | 0o600),', '_ => (Text::Snarf.qid(), S_IFREG | 0o600),'),
 'an-open-says-none': (T, '(open, self.text_qid(of))', '(open, of.qid())'),
 'the-layout-has-it-too': (T, '            Text::Keymap => 0,\n        };\n        Qid', '            Text::Keymap => self.shared.counts.count() as u32,\n        };\n        Qid'),
 'a-longer-one-is-the-last': (T, 'Text::Snarf => self.shared.counts.count() as u32,', 'Text::Snarf => u32::try_from(self.shared.counts.count()).unwrap_or(u32::MAX),'),
 'it-is-one-more': (T, 'Text::Snarf => self.shared.counts.count() as u32,', 'Text::Snarf => self.shared.counts.count() as u32 + 1,'),
 'what-was-told-is-not-kept': (A, '            self.told.store(count, Ordering::SeqCst);\n', ''),
 'a-question-knows-no-count': (A, 'since: since.max(told),', 'since,'),
 'a-question-knows-no-set': (A, 'since: since.max(told),', 'since: told,'),
 'a-question-has-the-lower-one': (A, 'since: since.max(told),', 'since: since.min(told),'),
 'what-was-told-outlives-the-counts': (A, 'in [(&self.since, since), (&self.told, told)] {', 'in [(&self.since, since)] {'),
 'what-was-set-outlives-the-counts': (A, 'in [(&self.since, since), (&self.told, told)] {', 'in [(&self.told, told)] {'),
 'both-go-back-by-one': (A, '            if count < was {\n', '            if count < since {\n'),
 'a-later-one-is-lost': (A, 'let _ = all.compare_exchange(was, count, o, o);', 'all.store(count, o);'),
 'a-lower-one-is-not-told': (A, '            self.told.store(count, Ordering::SeqCst);\n', '            self.told.fetch_max(count, Ordering::SeqCst);\n'),
 'one-that-ended-is-the-answer': (A, '        for _ in 0..2 {\n            let stood', '        for _ in 0..1 {\n            let stood'),
 'each-waits-its-own-time': (A, 'at.rests = stood.then(|| Instant::now() + A_REST);\n        }\n        None', 'at.rests = None;\n            let _ = stood;\n        }\n        None'),
 'a-set-is-not-kept': (A, '                self.since.store(count, Ordering::SeqCst);\n            }\n            Ok(count.is_some())', '                let _ = count;\n            }\n            Ok(count.is_some())'),
 'a-refused-set-is-taken': (A, 'Ok(count.is_some())', 'Ok(true)'),
 'no-end-to-the-wait': (B, 'soon: SOON,', 'soon: Duration::from_secs(60),'),
 'each-waits-again': (B, 'c.stands.map_or(begun, |stands| stands.min(begun))', 'begun'),
 'the-one-before-will-do': (B, 'while c.answered < mine {', 'while c.answered + 1 < mine {'),
 'it-stands-for-good': (B, '(c.answered, c.count, c.stands) = (asked, count, None);', '(c.answered, c.count) = (asked, count);'),
 'each-is-put-for-itself': (B, '        let asked = c.asked;\n', '        let asked = c.answered + 1;\n'),
 'a-panic-ends-the-thread': (B, 'catch_unwind(AssertUnwindSafe(|| pasteboard.count())).unwrap_or(0)', 'pasteboard.count()'),
 'the-thread-stays': (B, '        lock(&self.counting.0).closed = true;\n', ''),
 'an-empty-text-is-one': (A, 'Ok(text) => !text.is_empty(),', 'Ok(_) => true,'),
 'an-errno-is-a-text': (A, 'Err(errno) => *errno == E_FBIG,', 'Err(errno) => *errno != 0,'),
 'a-text-ends-it': (A, '            self.bare.store(count, Ordering::SeqCst);\n        }\n        said\n', '            self.bare.store(count, Ordering::SeqCst);\n        }\n        if is_there {\n            self.bare.store(-1, Ordering::SeqCst);\n        }\n        said\n'),
 'too-long-is-no-text': (A, 'Err(errno) => *errno == E_FBIG,', 'Err(errno) => *errno == 0,'),
 'without-a-look-it-stays': (A, 'at.or_else(|| wanted.then(|| self.told.load(Ordering::SeqCst)))', 'at.or_else(|| (!wanted).then_some(-1))'),
 'without-a-look-though-given-up': (A, 'at.or_else(|| wanted.then(|| self.told.load(Ordering::SeqCst)))', 'at.or_else(|| Some(self.told.load(Ordering::SeqCst)))'),
 'what-is-given-up-is-an-answer': (A, '*at = Some(count).filter(|_| wanted());', '*at = Some(count);'),
 'what-has-died-is-none': (A, '*at = Some(count).filter(|_| wanted());', '*at = Some(count).filter(|_| crashed);'),
 'what-is-left-alone-is-none': (A, '*at = count.or(skip.map(|(count, _)| count));', '*at = count;'),
 'a-bare-count-is-said': (A, 'count.filter(|&count| count != bare).unwrap_or(0)', '{ let _ = bare; count.unwrap_or(0) }'),
 'a-pause-looks-at-sets-alone': (A, 'if count < set.max(told) => {', 'if count < set => {'),
 'a-pause-looks-at-counts-alone': (A, 'if count < set.max(told) => {', 'if count < told => {'),
 'what-is-behind-goes-on': (A, '                            until = now;\n', '                            until = p.until;\n'),
 'a-pause-takes-nothing-back': (A, 'self.is_at(count, set, told);', ''),
 'only-an-answer-takes-back': (A, 'self.is_at(count, since, told);', 'if said.is_ok() { self.is_at(count, since, told); }'),
 'no-count-takes-it-back': (A, '        let bare = self.bare.load(Ordering::SeqCst);\n', '        if count.is_none() { self.told.store(0, Ordering::SeqCst); }\n        let bare = self.bare.load(Ordering::SeqCst);\n'),
 'a-set-is-not-seen': (A, '        let _setting = Setting::begins(&self.setting);\n', ''),
 'a-set-is-never-over': (A, '        self.0.fetch_sub(1, Ordering::SeqCst);\n', ''),
 'a-count-is-a-set': (A, 'self.setting.load(Ordering::SeqCst) != 0 ||', 'self.setting.load(Ordering::SeqCst) != 0 || self.sets.try_lock().is_err() ||'),
 'control-nothing': (A, '// The one that sets says the change count too', '// The one that sets says the change count as well'), 'control-a-word': (M, '/// The pasteboard\'s change count, or 0', '/// The change count of the pasteboard, or 0')}
bad = [f'ANCHOR {n} {(S/"interop"/f).read_text().count(a)}' for n, (f, a, b) in F.items() if (S/'interop'/f).read_text().count(a) != 1]
if bad: sys.exit('\n'.join(bad))
o = pathlib.Path(sys.argv[1]).resolve()
if sys.argv[2:] == ['check']: sys.exit(f'{len(F)} anchors')
o.mkdir(); x = []
for c in 'macline ninep libc objc2 block2 dispatch2 objc2_foundation objc2_app_kit objc2_core_foundation'.split(): x += ['--extern', f"{c}={max(glob.glob(f'{D}/lib{c}-*.rlib'), key=os.path.getmtime)}"]
def one(n):
    f, a, b = F[n]; d = o/n; (d/'t').mkdir(parents=True); shutil.copytree(S/'interop', d/'interop'); shutil.copy(S/'flush.rs', d); p = d/'interop'/f; p.write_text(p.read_text().replace(a, b))
    (d/'lib.rs').write_text('#![allow(dead_code, unused_imports)]\nmod interop;\nmod flush;\n#[cfg(test)]\nmod install { pub mod tests { pub struct Dir(pub std::path::PathBuf); impl Dir { pub fn new(_: &str) -> Dir { unimplemented!() } } } }\n')
    p = subprocess.run(['nice', '-n', '10', 'rustc', '--edition', '2021', '-A', 'warnings', '--test', 'lib.rs', '-L', f'dependency={D}'] + x + ['-o', 'iop'], cwd=d, capture_output=True, text=True, env=dict(os.environ, CARGO_PKG_VERSION='0.0.1'))
    if p.returncode: (d/'build').write_text(p.stderr); return n, 'DOES NOT BUILD', re.findall(r'(?m)^error.*', p.stderr)[:2]
    try: p = subprocess.run(['./iop'] + TESTS, cwd=d, capture_output=True, text=True, errors='replace', timeout=60, env=dict(os.environ, TMPDIR=str(d/'t')))
    except subprocess.TimeoutExpired as e: return n, 'red', 'stands', re.findall(r'(?m)^test (\S+) .*has been running', (e.stdout or b'').decode(errors='replace'))
    finally: os.remove(d/'iop')
    (d/'run').write_text(p.stdout + p.stderr); red = sorted(set(re.findall(r'(?m)^test \S*?(\w+) \.\.\. FAILED', p.stdout))); ran = re.findall(r'test result: \S+ (\d+) passed; (\d+) failed', p.stdout)
    return n, 'green' if p.returncode == 0 else 'red', ran, red
W = sys.argv[2:] or list(F); n_bad = 0
if W[0].startswith('part='): k, m = map(int, W[0][5:].split('/')); W = list(F)[k - 1::m]
with ThreadPoolExecutor(int(os.environ.get('SIDE', 2))) as e:
    for r in e.map(one, W):
        ok = r[1] == ('green' if r[0].startswith('control') else 'red'); n_bad += not ok; print('ok ' if ok else 'BAD', *r, flush=True)
print('END', len(W), 'rows,', n_bad, 'not as wanted')
