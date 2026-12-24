//! The Burrows-Wheeler transform and its inverse, by one thread and by several.
use std::sync::atomic::{AtomicUsize, Ordering::Relaxed};
use std::thread;
use std::time::Duration;

use furl_engine::base::SLACK;
use furl_engine::codec::bwt::{ForwardJob, InverseJob, MAX_BLOCK, MAX_LANES, Workspace, forward, inverse, piece_size};
use furl_tests::{Content, Guarded, Kind, Rng, hard_content, or_long};

/// By definition: sort all suffixes, the shorter one first when one is a prefix of the other.
fn by_definition(text: &[u8], lanes: usize) -> (Vec<u8>, Vec<u32>) {
    let (n, mut starts) = (text.len(), vec![0; lanes]);
    if n == 0 {
        return (Vec::new(), starts);
    }
    let mut order: Vec<usize> = (0..n).collect();
    order.sort_by(|a, b| text[*a..].cmp(&text[*b..]));
    let (piece, mut out) = (piece_size(n, lanes), vec![text[n - 1]]);
    for (i, at) in order.into_iter().enumerate() {
        if at % piece == 0 {
            starts[at / piece] = i as u32 + 1;
        }
        if at != 0 {
            out.push(text[at - 1]);
        }
    }
    (out, starts)
}
/// Proof in linear time: walking from the row of the sentinel must spell the text backwards and end in row starts[0]. A
/// column with that property is the transform of the text.
fn is_transform(text: &[u8], bwt: &[u8], starts: &[u32]) -> bool {
    let n = text.len();
    if n == 0 {
        return true;
    }
    let (piece, primary) = (piece_size(n, starts.len()), starts[0] as usize);
    if !(1..=n).contains(&primary) {
        return false;
    }
    let mut next = [0u32; 257];
    bwt.iter().for_each(|c| next[usize::from(*c) + 1] += 1);
    next[0] = 1;
    (1..257).for_each(|c| next[c] += next[c - 1]);
    let at = |row: usize| usize::from(bwt[row - usize::from(row > primary)]);
    let mut before = vec![0u32; n + 1];
    for row in (0..=n).filter(|row| *row != primary) {
        before[row] = next[at(row)];
        next[at(row)] += 1;
    }
    let mut row = 0;
    for i in (0..n).rev() {
        if row == primary || at(row) != usize::from(text[i]) {
            return false;
        }
        row = before[row] as usize;
        if i % piece == 0 && starts[i / piece] as usize != row {
            return false;
        }
    }
    row == primary && starts[n.div_ceil(piece)..].iter().all(|s| *s == 0)
}

fn any_lanes(rng: &mut Rng) -> usize {
    if rng.one_in(2) { 1 << rng.below(9) } else { 1 + rng.below(MAX_LANES) }
}
/// Something for everybody: helpers may come late, even after the end, or not at all.
fn helped(helpers: usize, rng: &mut Rng, work: &(dyn Fn() + Sync)) {
    thread::scope(|s| {
        for _ in 0..helpers {
            let late = if rng.one_in(2) { rng.below(5000) as u64 } else { 0 };
            s.spawn(move || {
                if late != 0 {
                    thread::sleep(Duration::from_micros(late));
                }
                work();
            });
        }
    });
}

fn check(what: &str, text: &[u8], rng: &mut Rng, space: &mut Workspace) {
    let (n, lanes) = (text.len(), any_lanes(rng));
    let what = format!("{what}, {n} bytes, {lanes} lanes");
    let (from, mut out) = (Guarded::of(text, SLACK), Guarded::new(n, SLACK));
    let mut starts = vec![0xdead_beef; lanes];
    unsafe {
        // by one thread, or by several
        let threads = if rng.one_in(3) { 2 + rng.below(4) } else { 1 };
        if threads == 1 {
            forward(from.ptr(), n, out.mut_ptr(), &mut starts, space);
        } else {
            let job = ForwardJob::new(from.ptr(), n, out.mut_ptr(), &mut starts, space, threads);
            helped(rng.below(threads + 2), rng, &|| job.work());
            job.finish();
        }
        assert!(from.intact(&what) == text, "{what}: the input has changed");
        let bwt = out.intact(&what);
        if n <= 300 {
            assert!((bwt.to_vec(), starts.clone()) == by_definition(text, lanes), "{what}: wrong transform");
        } else {
            assert!(is_transform(text, bwt, &starts), "{what}: wrong transform");
        }
        let mut back = Guarded::new(n, SLACK);
        assert!(inverse(out.ptr(), n, &starts, back.mut_ptr(), space), "{what}: refused");
        assert!(back.intact(&what) == text, "{what}: comes back wrong");
        // several threads use other tables, and one of them can do all of the work
        let mut back = Guarded::new(n, SLACK);
        let job = InverseJob::new(out.ptr(), n, &starts, back.mut_ptr(), space, rng.one_in(2));
        helped(rng.below(5), rng, &|| job.work());
        assert!(job.finish(), "{what}: the job refuses it");
        assert!(back.intact(&what) == text, "{what}: comes back wrong from a job");
    }
}

/// Cases side by side, each with its own numbers.
fn side_by_side(name: &str, cases: usize, f: impl Fn(usize, &mut Rng, &mut Workspace) + Sync) {
    let next = AtomicUsize::new(0);
    let seed = Rng::new(name).number();
    thread::scope(|s| {
        for _ in 0..8 {
            s.spawn(|| {
                let mut space = Workspace::default();
                loop {
                    let i = next.fetch_add(1, Relaxed);
                    if i >= cases {
                        break;
                    }
                    f(i, &mut Rng::from(seed.wrapping_add(i as u64)), &mut space);
                }
            });
        }
    });
}

#[test]
fn small_blocks() {
    let (mut rng, mut space) = (Rng::new("small blocks"), Workspace::default());
    for n in 0..=300 {
        for _ in 0..or_long(3, 20) {
            check("small", &hard_content(n, &mut rng), &mut rng, &mut space);
        }
    }
    // all strings of up to 7 characters over three letters, which covers every pattern of ties
    for n in 1..=7u32 {
        for code in 0..3usize.pow(n) {
            let text: Vec<u8> = (0..n).map(|i| (code / 3usize.pow(i) % 3 * 127) as u8).collect();
            check("every text", &text, &mut rng, &mut space);
        }
    }
}

#[test]
fn hard_texts() {
    side_by_side("hard texts", or_long(300, 5000), |i, rng, space| {
        let most = if i % 40 == 0 {
            9_000_000
        } else if i % 5 == 0 {
            2_000_000
        } else {
            300_000
        };
        let n = 1 + rng.below(most);
        check(&format!("hard text {i}"), &hard_content(n, rng), rng, space);
    });
}

/// Suffixes that agree for a long time and then differ, or do not differ at all.
#[test]
fn altered_contents() {
    side_by_side("altered", or_long(600, 10_000), |i, rng, space| {
        let mut content = Content::new("altered");
        content.rng = Rng::from(rng.number());
        // blocks below 128 KB go to another sorter than larger ones
        let most = if i % 100 == 0 {
            4 << 20
        } else if i % 8 == 0 {
            1_000_000
        } else {
            120_000
        };
        let size = 1 + rng.size(most);
        let mut b = content.any(size);
        for _ in 0..rng.below(5) {
            let n = b.len();
            match rng.below(7) {
                // followed by itself, perhaps with something in between
                0 => {
                    b.resize(n + rng.below(20), rng.number() as u8);
                    b.extend_from_within(if rng.one_in(3) { rng.below(n) } else { 0 }..n);
                }
                1 => {
                    for _ in 0..rng.size(60) {
                        let at = rng.below(b.len());
                        b[at] = rng.number() as u8;
                    }
                }
                2 => {
                    for _ in 0..rng.size(60) {
                        b.insert(rng.below(b.len()), rng.number() as u8);
                    }
                }
                // repeats at many distances
                3 => {
                    for _ in 0..rng.size(200) {
                        let length = 1 + rng.size(n / 2);
                        let from = rng.below(n - length + 1);
                        b.copy_within(from..from + length, rng.below(n - length + 1));
                    }
                }
                // runs and short periods
                4 => {
                    for _ in 0..1 + rng.below(6) {
                        let period = 1 + if rng.one_in(2) { rng.below(70) } else { 0 };
                        let from = rng.below(n);
                        for i in from + period..n.min(from + rng.size(5000)) {
                            b[i] = b[i - period];
                        }
                    }
                }
                // other types of suffixes
                5 => {
                    let mut map: Vec<u8> = (0..=255).collect();
                    rng.shuffle(&mut map);
                    b.iter_mut().for_each(|c| *c = map[usize::from(*c)]);
                }
                _ => b.reverse(),
            }
            b.truncate(most);
        }
        check(&format!("altered content {i}"), &b, rng, space);
    });
}

/// Sizes at which positions need all their bits, with long runs at either end.
#[test]
fn largest_blocks() {
    let mut rng = Rng::new("largest");
    let base = Content::new("largest").make(Kind::Text, MAX_BLOCK);
    let mut space = Workspace::default();
    for n in [MAX_BLOCK, MAX_BLOCK - 1, MAX_BLOCK - 200] {
        for run in or_long(&[209][..], &[0, 1, 9, 209, 5000]) {
            let mut text = base[..n].to_vec();
            text[n - run..].fill(0);
            text[..run / 2].fill(255);
            check(&format!("largest, runs of {run}"), &text, &mut rng, &mut space);
        }
    }
}

/// What it can tell. For everything else there are the checksums.
#[test]
fn impossible_starts() {
    let (text, mut space) = (Content::new("starts").make(Kind::Text, 1000), Workspace::default());
    let (from, mut out, mut back) = (Guarded::of(&text, SLACK), Guarded::new(1000, SLACK), Guarded::new(1000, SLACK));
    let mut starts = [0; 4];
    unsafe {
        forward(from.ptr(), 1000, out.mut_ptr(), &mut starts, &mut space);
        for bad in [0, 1001, u32::MAX] {
            for k in 0..4 {
                let mut s = starts;
                s[k] = bad;
                assert!(!inverse(out.ptr(), 1000, &s, back.mut_ptr(), &mut space), "{bad}");
            }
        }
        assert!(!inverse(out.ptr(), MAX_BLOCK + 1, &starts, back.mut_ptr(), &mut space));
        assert!(!inverse(out.ptr(), 1000, &[], back.mut_ptr(), &mut space));
        assert!(!inverse(out.ptr(), 1000, &[1; 257], back.mut_ptr(), &mut space));
    }
    back.intact("impossible starts");
}

/// Characters so far apart that no line of the packed table can hold them.
#[test]
fn rare_characters() {
    let mut space = Workspace::default();
    for n in [700_001usize, 6_000_001] {
        let symbols: Vec<u8> = (0..n).map(|k| if k % 2120 < 255 { (k % 2120 + 1) as u8 } else { 0 }).collect();
        let starts = [5, n as u32, 70_000];
        let (from, mut a, mut b) = (Guarded::of(&symbols, SLACK), Guarded::new(n, SLACK), Guarded::new(n, SLACK));
        unsafe {
            assert!(inverse(from.ptr(), n, &starts, a.mut_ptr(), &mut space));
            for crowded in [false, true] {
                let job = InverseJob::new(from.ptr(), n, &starts, b.mut_ptr(), &mut space, crowded);
                assert!(job.finish());
            }
        }
        // larger blocks are decoded in pairs, which lead elsewhere if the data was never the transform of anything
        assert!(n > 750_000 || a.intact("alone") == b.intact("job"));
    }
}
