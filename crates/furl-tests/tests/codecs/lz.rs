//! The LZ codec with context-mixed literals, whose blocks refer to each other.
use furl_engine::base::pool::{Pool, Priority};
use furl_engine::base::{Buffer, SLACK};
use furl_engine::codec::lz::*;
use furl_engine::codec::quick;
use furl_tests::{Content, Guarded, Kind, Rng, hard_content, or_long};

const EFFORTS: [Effort; 4] = [Effort::Quick, Effort::Fast, Effort::Normal, Effort::Thorough];

/// Pieces copied from anywhere before, with bytes in between: what a match finder has to work at.
fn copies(n: usize, rng: &mut Rng) -> Vec<u8> {
    let mut b = Vec::with_capacity(n + 600);
    while b.len() < n {
        for _ in 0..rng.below(6) {
            b.push(if rng.one_in(3) { rng.number() as u8 } else { (rng.below(16) * 8) as u8 });
        }
        if b.is_empty() {
            continue;
        }
        let from = if rng.one_in(2) { rng.below(b.len()) } else { b.len() - 1 - rng.below(b.len().min(300)) };
        for k in 0..2 + if rng.one_in(8) { rng.below(400) } else { rng.below(14) } {
            b.push(b[from + k]);
        }
    }
    b.truncate(n);
    b
}
fn any(n: usize, content: &mut Content, rng: &mut Rng) -> Vec<u8> {
    match rng.below(3) {
        0 => copies(n, rng),
        1 => hard_content(n, rng),
        _ => content.any(n),
    }
}

/// Packs a stream block by block, restores the blocks in random order and completes them in the right one. Returns the
/// size of all blocks together.
#[track_caller]
fn round_trip(
    stream: &[u8], borders: &[usize], effort: Effort, what: &str, pool: &Pool, rng: &mut Rng, space: &mut Workspace,
) -> usize {
    let (n, mut borders) = (stream.len(), borders.to_vec());
    let alone = effort == Effort::Quick;
    if alone {
        // the quickest way only looks within a block, which must not be large
        for i in (1..borders.len()).rev() {
            let (begin, end) = (borders[i - 1], borders[i]);
            borders.splice(i..i, (begin..end).step_by(quick::MAX_BLOCK).skip(1));
        }
    }
    let input = [stream, &[0xee; SLACK]].concat();
    let blocks: Vec<_> = borders.windows(2).map(|w| (w[0], w[1])).collect();
    let what = format!("{what}, {effort:?}, {n} bytes");
    let far =
        (!alone).then(|| unsafe { FarIndex::new(&input[..n], &borders, effort, pool, Priority::Normal) }.unwrap());
    let (mut total, mut packed, mut hints) = (0, Vec::new(), Buffer::new());
    for (i, (begin, end)) in blocks.iter().enumerate() {
        let most = bound(end - begin);
        let mut out = Guarded::new(most, 0);
        let hints = far.as_ref().map_or(&[][..], |f| f.matches(i, &mut hints));
        let size = unsafe { encode(input.as_ptr(), *begin, *end, hints, effort, out.mut_ptr(), space) };
        assert!(size <= most, "{what}");
        total += if size == 0 { end - begin } else { size };
        packed.push(out.intact(&what)[..size].to_vec());
    }
    let mut back = Guarded::new(n, 0);
    let to = back.mut_ptr();
    let mut order: Vec<usize> = (0..blocks.len()).collect();
    rng.shuffle(&mut order);
    let mut all = vec![(Vec::new(), false); blocks.len()];
    for i in order {
        let ((begin, end), (copies, open)) = (blocks[i], &mut all[i]);
        let (size, place) = (end - begin, to.wrapping_add(begin));
        if packed[i].is_empty() {
            unsafe { stream[begin..end].as_ptr().copy_to_nonoverlapping(place, size) };
            continue;
        }
        let from = Guarded::of(&packed[i], SLACK);
        let good = unsafe { decode(from.ptr(), packed[i].len(), place, size, begin as u64, copies, open, space) };
        assert!(good, "{what}: block {i} is refused");
    }
    for ((begin, end), (copies, open)) in blocks.iter().zip(&all) {
        if *open {
            unsafe { resolve(to.wrapping_add(*begin), end - begin, copies) };
        }
    }
    assert!(back.intact(&what) == stream, "{what}: comes back wrong");
    total
}
struct Bench {
    pool: Pool,
    rng: Rng,
    content: Content,
    space: Workspace,
}
impl Bench {
    fn new(name: &str) -> Self {
        let (rng, content) = (Rng::new(name), Content::new(name));
        Self { pool: Pool::new(4).unwrap(), rng, content, space: Workspace::default() }
    }
    fn any(&mut self, n: usize) -> Vec<u8> {
        any(n, &mut self.content, &mut self.rng)
    }
    #[track_caller]
    fn round_trip(&mut self, stream: &[u8], borders: &[usize], effort: Effort, what: &str) -> usize {
        round_trip(stream, borders, effort, what, &self.pool, &mut self.rng, &mut self.space)
    }
}

#[test]
fn sizes_and_borders() {
    let mut x = Bench::new("borders");
    for n in (0..=300).step_by(or_long(7, 1)) {
        for kind in Kind::ALL {
            let b = x.content.make(kind, n);
            for effort in EFFORTS {
                x.round_trip(&b, &[0, n], effort, "small");
            }
        }
    }
    for i in 0..or_long(60, 1500) {
        let n = 1 + x.rng.below(if i % 10 == 0 { 3_000_000 } else { 200_000 });
        let b = x.any(n);
        let mut borders = vec![0];
        while *borders.last().unwrap() < n {
            let most = if x.rng.one_in(3) { n / 8 + 1 } else { n };
            borders.push(n.min(borders.last().unwrap() + 1 + x.rng.below(most)));
        }
        let effort = *x.rng.pick(&EFFORTS);
        x.round_trip(&b, &borders, effort, &format!("round {i}"));
    }
}

/// Repeats across blocks have to be found and pay off.
#[test]
fn far_repeats() {
    let mut x = Bench::new("far");
    let b = x.content.make(Kind::Random, 400_000).repeat(2);
    let size = x.round_trip(&b, &[0, 200_000, 400_000, 600_000, 800_000], Effort::Normal, "repeat");
    assert!(size < 404_000, "a repeat of 400000 bytes took {}", size - 400_000);
}
/// What the search over the whole stream reports must be sorted, lie inside of the stream and be real but for rare
/// accidents.
#[test]
fn far_matches_are_possible() {
    let mut x = Bench::new("far matches");
    for i in 0..or_long(60, 800) {
        let n = 1 + x.rng.below(900_000);
        let mut b = if i % 3 != 0 { x.content.make(Kind::Random, n) } else { x.any(n) };
        let length = (n / 3).min(40 + x.rng.below(200));
        let from = x.rng.below(n / 3 + 1);
        let to = n - length - x.rng.below(n / 3 + 1);
        b.copy_within(from..from + length, to);
        b.resize(n + SLACK, 0);
        let mut borders = vec![0];
        while *borders.last().unwrap() < n {
            borders.push(n.min(borders.last().unwrap() + 1 + x.rng.below(400_000)));
        }
        let effort = EFFORTS[1 + i % 3]; // not the quickest
        let index = unsafe { FarIndex::new(&b[..n], &borders, effort, &x.pool, Priority::Normal) }.unwrap();
        let (mut room, mut found, mut real, mut all) = (Buffer::new(), false, 0, 0);
        for (k, w) in borders.windows(2).enumerate() {
            let mut last = 0;
            for m in index.matches(k, &mut room) {
                let (place, distance) = (w[0] + m.at as usize, m.distance as usize);
                assert!(m.at >= last && place < w[1] && distance != 0, "round {i}");
                assert!(place >= distance + HINT_REACH as usize, "round {i}");
                last = m.at;
                real += usize::from(b[place..place + 6] == b[place - distance..][..6]);
                all += 1;
                found |= (to..to + length).contains(&place) && distance == to - from;
            }
        }
        // places are compared by 29 bits of a hash, every one with all before it
        assert!(all - real <= n / 500 + 10, "round {i}: only {real} of {all} matches are real");
        if i % 3 != 0 && from >= HINT_REACH as usize && to - from > 40_000 {
            assert!(found, "round {i}: a repeat of {length} bytes at distance {} was missed", to - from);
        }
    }
}

/// The result must not depend on what a workspace was used for before or on the bytes behind the data.
#[test]
fn always_the_same() {
    let mut x = Bench::new("the same");
    for i in 0..or_long(60, 800) {
        let n = 1 + x.rng.below(if i % 8 == 0 { 200_000 } else { 3000 });
        let b = x.any(n);
        let borders = [0, n / 3, n];
        // a place where the last few bytes were seen before
        let same = n.min(3 + x.rng.below(5));
        let places: Vec<usize> = (0..n - same).filter(|i| b[*i..*i + same] == b[n - same..]).collect();
        let place = if places.is_empty() { 0 } else { *x.rng.pick(&places) + same };
        for effort in EFFORTS {
            let mut first = None;
            // zeros, random bytes, or what followed the last time
            for variant in 0..3 {
                let mut input = b.clone();
                input.extend((0..SLACK).map(|k| match variant {
                    0 => 0,
                    1 => x.rng.number() as u8,
                    _ => b[(place + k) % n],
                }));
                let far = unsafe { FarIndex::new(&input[..n], &borders, effort, &x.pool, Priority::Normal) };
                let (far, mut hints, mut all) = (far.unwrap(), Buffer::new(), Vec::new());
                let mut fresh = Workspace::default();
                let space = if variant == 0 { &mut fresh } else { &mut x.space };
                for (k, w) in borders.windows(2).enumerate() {
                    let mut out = Guarded::new(bound(w[1] - w[0]), 0);
                    let hints = if effort == Effort::Quick { &[] } else { far.matches(k, &mut hints) };
                    let size = unsafe { encode(input.as_ptr(), w[0], w[1], hints, effort, out.mut_ptr(), space) };
                    all.push(out.intact("encoder")[..size].to_vec());
                }
                assert!(*first.get_or_insert_with(|| all.clone()) == all, "round {i}, {n} bytes, {effort:?}");
            }
        }
    }
}

/// Records made of the same few words, each with a number that belongs to it alone, in random order. The words were all
/// seen a moment ago, so only the number tells which record comes back; from there the parser has to follow it back to
/// where it begins.
#[test]
fn records_that_come_back() {
    let mut x = Bench::new("records");
    let records: Vec<Vec<u8>> = (0..200)
        .map(|_| {
            let words = ["the ", "of ", "and ", "compression ", "int ", "return ", "while ", "buffer "];
            let mut r = Vec::new();
            while r.len() < 120 {
                r.extend_from_slice(x.rng.pick(&words).as_bytes());
            }
            r.truncate(120);
            r.extend_from_slice(&x.rng.number().to_le_bytes());
            r
        })
        .collect();
    let mut b = records.concat();
    let once = b.len();
    const REPEATS: usize = 1500;
    for _ in 0..REPEATS {
        b.extend_from_slice(x.rng.pick(&records));
    }
    for effort in [Effort::Normal, Effort::Thorough] {
        let first = x.round_trip(&b[..once], &[0, once], effort, "records once");
        let all = x.round_trip(&b, &[0, b.len()], effort, "records");
        assert!(all - first < REPEATS * 7 / 2, "{effort:?}: {REPEATS} records took {} bytes", all - first);
    }
}
/// Of two matches that both cover more than sixteen bytes, the longer one has to win although the other one is nearer.
#[test]
fn the_longer_match_wins() {
    let mut x = Bench::new("longer");
    const PIECES: usize = 1000;
    const ROUNDS: usize = 2000;
    const SIZE: usize = 60;
    let pieces = x.content.make(Kind::Random, PIECES * SIZE);
    let (mut b, mut fresh) = (pieces.clone(), pieces.len());
    for _ in 0..ROUNDS {
        // the beginning of a piece, some other bytes, and all of it
        let piece = &pieces[x.rng.below(PIECES) * SIZE..][..SIZE];
        b.extend_from_slice(&piece[..17 + x.rng.below(30)]);
        for _ in 0..1 + x.rng.below(20) {
            b.push(x.rng.number() as u8);
            fresh += 1;
        }
        b.extend_from_slice(piece);
    }
    for effort in [Effort::Normal, Effort::Thorough] {
        let all = x.round_trip(&b, &[0, b.len()], effort, "longer matches");
        assert!(all - fresh < ROUNDS * 15 / 2, "{effort:?}: {ROUNDS} rounds took {} bytes", all - fresh);
    }
}

/// Lengths around the limits of the parser, which moves in hops of sixteen, takes matches of 64 bytes at once and decides
/// about two thousand positions at a time; and distances around 65536, as some of its tables hold positions modulo that.
#[test]
fn lengths_and_distances() {
    const LENGTHS: [usize; 22] =
        [2, 3, 15, 16, 17, 31, 32, 33, 47, 48, 49, 62, 63, 64, 65, 66, 79, 80, 81, 128, 1984, 2048];
    const DISTANCES: [usize; 16] =
        [1, 2, 3, 4, 7, 8, 2047, 2048, 2049, 32768, 65532, 65535, 65536, 65537, 65540, 131_072];
    let mut x = Bench::new("lengths");
    for i in 0..or_long(150, 3000) {
        let letters = 1 + x.rng.below(256);
        let mut b = Vec::<u8>::new();
        let n = 1 + x.rng.below(if i % 4 == 0 { 300_000 } else { 5000 });
        let most = 1 + x.rng.below(4000);
        while b.len() < n {
            for _ in 0..x.rng.below(4) {
                b.push(x.rng.below(letters) as u8);
            }
            let distance = if i % 4 == 0 { *x.rng.pick(&DISTANCES) } else { 1 + x.rng.below(most) };
            let length = if i % 8 == 0 { 1 + x.rng.below(5000) } else { *x.rng.pick(&LENGTHS) };
            for _ in 0..length {
                b.push(if b.len() < distance { x.rng.below(letters) as u8 } else { b[b.len() - distance] });
            }
        }
        b.truncate(n);
        // a block that begins with a repeat of the very first bytes of the stream
        let cut = x.rng.below(n + 1);
        let same = cut.min(n - cut).min(1 + x.rng.below(200));
        b.copy_within(..same, cut);
        let borders = if cut == 0 || cut == n { vec![0, n] } else { vec![0, cut, n] };
        x.round_trip(&b, &borders, EFFORTS[i % 4], "lengths");
    }
}
