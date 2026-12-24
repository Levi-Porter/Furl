//! The quick LZ codec.
use furl_engine::base::SLACK;
use furl_engine::codec::quick::{MAX_BLOCK, Workspace, bound, decode, encode};
use furl_tests::{Content, Guarded, Kind, Rng, hard_content, or_long};

fn pack(data: &[u8], behind: u8, space: &mut Workspace) -> Vec<u8> {
    let n = data.len();
    let input = [data, &[behind; SLACK]].concat();
    let mut out = Guarded::new(bound(n), SLACK);
    let size = unsafe { encode(input.as_ptr(), n, out.mut_ptr(), space) };
    assert!(size == 0 || size < n, "{n} bytes became {size}");
    out.intact("encoder")[..size].to_vec()
}
fn unpack(packed: &[u8], n: usize, space: &mut Workspace) -> Option<Vec<u8>> {
    let (from, mut back) = (Guarded::of(packed, SLACK), Guarded::new(n, 0));
    let good = unsafe { decode(from.ptr(), packed.len(), back.mut_ptr(), n, space) };
    let back = back.intact("decoder");
    good.then(|| back.to_vec())
}
#[track_caller]
fn round_trip(data: &[u8], what: &str, space: &mut Workspace) -> Vec<u8> {
    let packed = pack(data, 0xee, space);
    if !packed.is_empty() {
        let back = unpack(&packed, data.len(), space);
        assert!(back.is_some_and(|b| b == data), "{what}, {} bytes", data.len());
    }
    packed
}

#[test]
fn all_sizes() {
    let (mut content, mut rng) = (Content::new("sizes"), Rng::new("sizes"));
    let mut space = Workspace::default();
    // around the limits of blocks, segments and whatever the code does in steps
    let limits = [2048, 4096, 65536, 1 << 18, 2 << 18, MAX_BLOCK];
    let around = limits.iter().flat_map(|at| (at - 20..=at + 20).step_by(or_long(5, 1)));
    for n in (0..=300).chain(around).filter(|n| *n <= MAX_BLOCK) {
        let kinds = if n < 100_000 { &Kind::ALL[..] } else { &[*rng.pick(&Kind::ALL)] };
        for kind in kinds {
            round_trip(&content.make(*kind, n), &format!("{kind:?}"), &mut space);
        }
        round_trip(&hard_content(n, &mut rng), "hard", &mut space);
    }
    for i in 0..or_long(200, 3000) {
        let n = 1 + rng.below(if i % 4 == 0 { MAX_BLOCK } else { 100_000 });
        let data = if i % 2 == 0 { content.any(n) } else { hard_content(n, &mut rng) };
        round_trip(&data, "any", &mut space);
    }
}

/// The match finder works in batches of 2 KB and stops a little before the end of a segment. Here both borders lie close
/// together. There is only noise around them, but for a match that repeats the distance of an earlier one.
#[test]
fn matches_at_the_end() {
    let (mut rng, mut space) = (Rng::new("ends"), Workspace::default());
    for batches in 1..=3 {
        for more in 0..=80 {
            for last in 3..=60 {
                let mut b: Vec<u8> = (0..2048 * batches + more).map(|_| rng.number() as u8).collect();
                let (n, distance, early) = (b.len(), 40 + rng.below(900), 1000 + rng.below(500));
                (early..early + 40).for_each(|i| b[i] = b[i - distance]);
                (n - last..n).for_each(|i| b[i] = b[i - distance]);
                round_trip(&b, "a match at the end", &mut space);
            }
        }
    }
}

/// Nothing but the data may decide what comes out: neither what a workspace was used for before nor what lies behind.
#[test]
fn always_the_same() {
    let (mut content, mut rng) = (Content::new("same"), Rng::new("same"));
    let mut used = Workspace::default();
    for _ in 0..or_long(40, 500) {
        let (n, other) = (1 + rng.below(600_000), 1 + rng.below(600_000));
        let data = content.any(n);
        let first = pack(&data, 0, &mut Workspace::default());
        pack(&content.any(other), 0x11, &mut used);
        assert!(pack(&data, rng.number() as u8, &mut used) == first, "{n} bytes");
    }
}

/// Data that does shrink has to: no part of the codec may be switched off by mistake.
#[test]
fn it_is_worth_it() {
    let (mut content, mut space) = (Content::new("gain"), Workspace::default());
    let n = 300_000;
    for (kind, most) in [(Kind::Zeros, 200), (Kind::Repeats, n / 10), (Kind::Text, n / 2), (Kind::Code, n / 5)] {
        let size = round_trip(&content.make(kind, n), &format!("{kind:?}"), &mut space).len();
        assert!(size != 0 && size < most, "{kind:?} became {size}");
    }
}

/// Whatever is missing at the end or too much is noticed.
#[test]
fn wrong_sizes() {
    let (mut content, mut rng) = (Content::new("wrong"), Rng::new("wrong"));
    let mut space = Workspace::default();
    for _ in 0..or_long(60, 1000) {
        let n = 64 + rng.below(20_000);
        let packed = round_trip(&content.any(n), "any", &mut space);
        if packed.is_empty() {
            continue;
        }
        for cut in packed.len().saturating_sub(20)..packed.len() {
            assert!(unpack(&packed[..cut], n, &mut space).is_none(), "{cut} of {} bytes", packed.len());
        }
        assert!(unpack(&[&packed[..], &[7]].concat(), n, &mut space).is_none());
        for wrong in [rng.below(n), n + 1 + rng.below(100)] {
            unpack(&packed, wrong, &mut space);
        }
    }
}
