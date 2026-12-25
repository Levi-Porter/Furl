//! What a packer would do next. Nearly all streams of DEFLATE come from zlib or one of its descendants, which look for matches along
//! chains of places with the same hash and take the first one that is long enough. Whoever knows the content and the settings
//! knows what they chose.
use core::arch::x86_64::*;

use crate::base::pool::cancel_point;
use crate::base::{heap, likely, load};

/// How far back a match can lie, and how long it can be.
pub const WINDOW: usize = 32768;
pub const LONGEST: usize = 258;
/// How much `Manner::parts` packs at a time.
pub const PART: usize = 1 << 16;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Parse {
    /// Takes the match it finds (`deflate_fast`).
    Fast,
    /// Looks whether there is a longer one at the next place (`deflate_slow`).
    Lazy,
    /// Looks whether the match behind this one can begin earlier (`deflate_medium` of zlib-ng).
    Medium,
    /// Only sees runs of one byte (`Z_RLE`).
    Runs,
    /// Only bytes (`Z_HUFFMAN_ONLY`).
    Bytes,
}
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Hash {
    /// Three bytes, as in the original, with 15 and with 16 bits.
    Usual,
    Large,
    /// CRC-32C of three bytes and of four.
    Crc3,
    Crc4,
    /// Four bytes, as in zlib-ng.
    Four,
}
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Manner {
    pub parse: Parse,
    pub hash: Hash,
    /// With a match of this length only a quarter of the chain is looked at for a better one.
    good: u16,
    /// From this length on nobody looks for a better one. `Fast`: the inside of longer ones is not remembered.
    lazy: u16,
    /// Long enough to stop looking.
    nice: u16,
    /// Places to look at.
    chain: u16,
    /// Shorter matches are not worth it, ...
    least: u16,
    /// ... and neither are those of three bytes that are farther away than this.
    near: u16,
    /// Changes over to other chains, for matches that begin later (`longest_match_slow` of zlib-ng).
    slow: bool,
    /// Gives up as soon as a place that looks good is no better after all (zlib-ng below level 5).
    hasty: bool,
    /// The last place inside of a match is remembered even if the others are not.
    last: bool,
    /// Every 64 KB are packed without the others, with an empty block in between, as in the packages of Windows.
    pub parts: bool,
}
impl Manner {
    const fn new(parse: Parse, hash: Hash, [good, lazy, nice, chain]: [u16; 4]) -> Manner {
        let near = if matches!(parse, Parse::Lazy) { 4096 } else { u16::MAX };
        Manner {
            parse,
            hash,
            good,
            lazy,
            nice,
            chain,
            least: 3,
            near,
            slow: false,
            hasty: false,
            last: false,
            parts: false,
        }
    }
    /// zlib-ng, zlib-rs
    const fn next(parse: Parse, level: [u16; 4]) -> Manner {
        let slow = level[3] > 1024;
        let (hash, least) = if slow { (Hash::Usual, 3) } else { (Hash::Four, 4) };
        // its level 1 is another one, see `is_quick()`
        let hasty = matches!(parse, Parse::Fast) && level[3] > 1;
        Manner { least, near: u16::MAX, slow, hasty, last: hasty, ..Self::new(parse, hash, level) }
    }
    /// Intel's version, which came with .NET from version 2.1 to 8.
    const fn intel(hash: Hash, level: [u16; 4]) -> Manner {
        Manner { near: 12000, ..Self::new(Parse::Medium, hash, level) }
    }
    /// For pictures (`Z_FILTERED`), which are full of short matches by chance.
    const fn filtered(hash: Hash, level: [u16; 4]) -> Manner {
        Manner { least: 6, ..Self::new(Parse::Lazy, hash, level) }
    }
    const fn in_parts(level: [u16; 4]) -> Manner {
        Manner { parts: true, ..Self::new(Parse::Lazy, Hash::Usual, level) }
    }
    /// Only looks at one place (`deflate_quick`).
    const fn is_quick(&self) -> bool {
        self.chain == 1
    }
    /// How far back a match may lie. Most keep some distance from the end of the window.
    const fn farthest(&self) -> usize {
        if self.is_quick() && matches!(self.hash, Hash::Crc4) { WINDOW - 1 } else { WINDOW - 262 }
    }
}
/// Notes name them by their number, so new ones only come at the end. The most frequent ones are the first.
pub static MANNERS: [Manner; 69] = {
    use Hash::*;
    use Parse::*;
    // of the levels of zlib
    const L1: [u16; 4] = [4, 4, 8, 4];
    const L2: [u16; 4] = [4, 5, 16, 8];
    const L3: [u16; 4] = [4, 6, 32, 32];
    const L4: [u16; 4] = [4, 4, 16, 16];
    const L5: [u16; 4] = [8, 16, 32, 32];
    const L6: [u16; 4] = [8, 16, 128, 128];
    const L7: [u16; 4] = [8, 32, 128, 256];
    const L8: [u16; 4] = [32, 128, 258, 1024];
    const L9: [u16; 4] = [32, 258, 258, 4096];
    // one place, and nothing inside of matches is remembered
    const QUICK: [u16; 4] = [258, 0, 258, 1];
    [
        Manner::new(Lazy, Usual, L6),
        Manner::new(Lazy, Usual, L9),
        Manner::next(Medium, L6),
        Manner::intel(Crc3, L6),
        Manner::next(Lazy, L9),
        Manner::new(Lazy, Usual, L8),
        Manner::new(Lazy, Usual, L7),
        Manner::new(Lazy, Usual, L5),
        Manner::new(Lazy, Usual, L4),
        Manner::new(Fast, Usual, L1),
        Manner::new(Fast, Usual, L2),
        Manner::new(Fast, Usual, L3),
        // with more memory
        Manner::new(Lazy, Large, L6),
        Manner::new(Lazy, Large, L9),
        Manner::new(Lazy, Large, L8),
        Manner::new(Lazy, Large, L7),
        Manner::new(Lazy, Large, L5),
        Manner::new(Lazy, Large, L4),
        Manner::new(Fast, Large, L1),
        Manner::new(Fast, Large, L2),
        Manner::new(Fast, Large, L3),
        // with the instruction for CRC-32C
        Manner::new(Lazy, Crc3, L6),
        Manner::new(Lazy, Crc3, L9),
        Manner::new(Lazy, Crc3, L8),
        Manner::new(Lazy, Crc3, L7),
        Manner::new(Lazy, Crc4, L6),
        Manner::new(Lazy, Crc4, L9),
        Manner::new(Lazy, Crc4, L8),
        Manner::new(Lazy, Crc4, L7),
        Manner::new(Lazy, Crc4, L5),
        Manner::new(Lazy, Crc4, L4),
        Manner::new(Fast, Crc4, L1),
        Manner::new(Fast, Crc4, L2),
        Manner::new(Fast, Crc4, L3),
        Manner::intel(Crc4, L5),
        Manner::intel(Crc4, L4),
        Manner::new(Fast, Crc4, QUICK),
        // zlib-ng
        Manner::next(Fast, QUICK),
        Manner::next(Fast, [4, 4, 8, 4]),
        // these two go the way of the higher levels, but without looking ahead
        Manner::next(Fast, [4, 16 * 6, 16, 6]),
        Manner::next(Fast, [4, 16 * 12, 32, 24]),
        Manner::next(Medium, L5),
        Manner::next(Lazy, L7),
        Manner::next(Lazy, L8),
        // pictures
        Manner::filtered(Usual, L6),
        Manner::filtered(Usual, L9),
        Manner::filtered(Usual, L8),
        Manner::filtered(Usual, L7),
        Manner::filtered(Usual, L5),
        Manner::filtered(Usual, L4),
        Manner::filtered(Large, L9),
        Manner::filtered(Large, L8),
        Manner::filtered(Large, L7),
        Manner::filtered(Large, L6),
        Manner::filtered(Large, L5),
        Manner::filtered(Large, L4),
        Manner::filtered(Crc3, L6),
        Manner::filtered(Crc3, L9),
        Manner::filtered(Crc4, L6),
        Manner { least: 6, ..Manner::next(Medium, L6) },
        Manner { least: 6, ..Manner::next(Lazy, L7) },
        Manner { least: 6, ..Manner::next(Lazy, L9) },
        Manner::new(Bytes, Usual, L6),
        Manner::new(Runs, Usual, L6),
        // packages of Windows
        Manner::in_parts(L6),
        Manner::in_parts(L9),
        Manner::in_parts(L4),
        Manner::in_parts(L5),
        Manner::in_parts(L8),
    ]
};

/// What comes next in a stream: a single byte, or `length` bytes that were there `distance` before. A byte has length 1.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Token {
    pub length: u16,
    pub distance: u16,
}
impl Token {
    pub const BYTE: Self = Self { length: 1, distance: 0 };
    pub fn is_match(self) -> bool {
        self.length > 1
    }
}

/// Places with the same hash.
pub struct Chains {
    /// The last one, plus 1. 0: none.
    head: [u32; 1 << 16],
    /// From a place in the window back to the one before it. 0: none.
    before: [u16; WINDOW],
    ahead: Ahead,
}
impl Chains {
    /// They are too large for the stack.
    pub fn new() -> Box<Self> {
        unsafe { heap::zeroed() } // nothing but numbers
    }
}

/// What is known about a place from the bytes behind it. For packers that remember every place, all of this can be found out in advance, a
/// stretch at a time.
#[derive(Clone, Copy)]
#[repr(C, align(8))]
struct Place {
    /// Back to the place before it with the same hash. 0: none.
    before: u16,
    /// Its number among those. Only differences mean something.
    number: u16,
    /// Back to the one before it with the same four and the same six bytes, or at least a hash of them.
    four: u16,
    six: u16,
}
struct Ahead {
    places: [Place; RING],
    /// The last places for every hash, counted from `base`. What is no more than `floor` is not there any more.
    last: [u16; 1 << 16],
    last_four: [u16; 1 << 15],
    last_six: [u16; 1 << 15],
    /// The next place, counted in the same way. That goes on from one use to the next, so that nothing has to be cleared.
    next: usize,
    floor: u16,
}
/// More than the window and a stretch.
const RING: usize = 1 << 16;
/// How many places are looked at in advance.
const STRETCH: usize = 1 << 12;
impl Ahead {
    /// From now on nothing is there.
    fn forget(&mut self) {
        self.make_room();
        self.floor = (self.next - 1) as u16;
    }
    /// Numbers for another stretch.
    fn make_room(&mut self) {
        if self.next == 0 {
            self.next = 1; // 0 means none
        }
        if self.next + STRETCH <= RING {
            return;
        }
        // all of the window has to stay
        const BACK: u16 = (RING - WINDOW - STRETCH) as u16;
        let down = |list: &mut [u16]| list.iter_mut().for_each(|x| *x = x.saturating_sub(BACK));
        down(&mut self.last);
        down(&mut self.last_four);
        down(&mut self.last_six);
        self.floor = self.floor.saturating_sub(BACK);
        self.next -= usize::from(BACK);
    }
    /// The places [begin, end), a stretch at most, of bytes that the packer sees up to `seen`.
    fn prepare(&mut self, bytes: &[u8], begin: usize, end: usize, seen: usize, kind: Hash) {
        self.make_room();
        match kind {
            Hash::Usual => self.prepare_with(bytes, begin, end, seen, 3, |w| hash_of(Hash::Usual, w)),
            Hash::Large => self.prepare_with(bytes, begin, end, seen, 3, |w| hash_of(Hash::Large, w)),
            Hash::Crc3 => self.prepare_with(bytes, begin, end, seen, 3, |w| hash_of(Hash::Crc3, w)),
            Hash::Crc4 => self.prepare_with(bytes, begin, end, seen, 3, |w| hash_of(Hash::Crc4, w)),
            Hash::Four => self.prepare_with(bytes, begin, end, seen, 4, |w| hash_of(Hash::Four, w)),
        }
    }
    #[inline(always)]
    fn prepare_with(
        &mut self, bytes: &[u8], begin: usize, end: usize, seen: usize, width: usize, hash: impl Fn(u32) -> usize,
    ) {
        let Self { places, last, last_four, last_six, floor, .. } = self;
        let floor = *floor;
        let first = self.next;
        let mut one = |at: usize, word: u64, left: usize| {
            let now = (first + at - begin) as u16;
            let back = |last: &mut u16| {
                let x = core::mem::replace(last, now);
                if x > floor { now - x } else { 0 }
            };
            let mut x = Place { before: 0, number: 0, four: 0, six: 0 };
            if left >= width {
                x.before = back(&mut last[hash(word as u32) & 0xffff]);
                x.number = places[at.wrapping_sub(x.before.into()) % RING].number.wrapping_add(1);
            }
            if left >= 4 {
                x.four = back(&mut last_four[((word as u32).wrapping_mul(2_654_435_761) >> 17) as usize]);
            }
            if left >= 6 {
                x.six = back(&mut last_six[((word << 16).wrapping_mul(0x9e37_79b1_85eb_ca87) >> 49) as usize]);
            }
            places[at % RING] = x;
        };
        // nearly everywhere there are enough bytes for all of it
        let easy = end.min(seen.saturating_sub(7)).max(begin);
        for at in begin..easy {
            one(at, unsafe { load::<u64>(bytes.as_ptr().add(at)) }, 8);
        }
        for at in easy..end {
            let word = bytes[at..bytes.len().min(at + 8)].iter().rev().fold(0, |word, b| word << 8 | u64::from(*b));
            one(at, word, seen - at);
        }
        self.next += end - begin;
    }
}
/// The packers' own hashes of the next bytes.
#[inline(always)]
fn hash_of(kind: Hash, word: u32) -> usize {
    let (a, b, c) = (word & 0xff, word >> 8 & 0xff, word >> 16 & 0xff);
    let hash = match kind {
        Hash::Usual => (a << 10 ^ b << 5 ^ c) & 0x7fff,
        Hash::Large => (a << 12 ^ b << 6 ^ c) & 0xffff,
        Hash::Crc3 => unsafe { _mm_crc32_u32(0, word & 0xff_ffff) & 0x7fff },
        Hash::Crc4 => unsafe { _mm_crc32_u32(0, word) & 0x7fff },
        Hash::Four => word.wrapping_mul(2_654_435_761) >> 16,
    };
    hash as usize
}

/// A match on its way in `Parse::Medium`.
#[derive(Clone, Copy)]
struct Match {
    from: usize,
    at: usize,
    length: usize,
}

pub struct Foresight<'a> {
    /// What came before, as far as matches can refer to it, and then the content.
    bytes: &'a [u8],
    manner: Manner,
    chains: &'a mut Chains,
    /// Whether all places are in `Chains::ahead`, and that long before they are needed. If not, they are noted one by one.
    is_ahead: bool,
    /// Hardly anybody refers to the very first byte of a stream: its place is 0, which means none.
    first: usize,
    /// How far the packer sees.
    end: usize,
    /// Everything before this is in the chains, or has been left out of them for good.
    noted: usize,
    /// Found already while looking ahead.
    next: Option<Match>,
    /// So that no stream, however it was made up, keeps anybody busy for ever.
    patience: u64,
    guesses: u32,
}
/// How many places may be looked at. Most files take less than five for every byte, some pictures and packages thirty. If there is much
/// content in one unit it is because of long matches, which take next to none.
const fn patience_for(bytes: usize) -> u64 {
    const FIRST: u64 = 3 << 19;
    let n = bytes as u64;
    let first = if n < FIRST { n } else { FIRST };
    (first + 4096) * 48 + (n - first) * 6
}

impl<'a> Foresight<'a> {
    /// `window`: how much of it came before. Nothing at the beginning of a stream. `inside`: for `Manner::parts`, how much of the part
    /// that is being packed.
    pub fn new(bytes: &'a [u8], manner: Manner, window: usize, inside: usize, chains: &'a mut Chains) -> Self {
        let is_ahead = manner.parse == Parse::Lazy && !manner.slow;
        if is_ahead {
            chains.ahead.forget();
        } else {
            chains.head.fill(0);
        }
        let patience = patience_for(bytes.len());
        let first = usize::from(window == 0 && !manner.is_quick());
        let (mut noted, mut end) = (0, bytes.len());
        if manner.parts {
            (noted, end) = (window.saturating_sub(inside), end.min((window + PART).saturating_sub(inside)));
        }
        Self { bytes, manner, chains, is_ahead, first, end, noted, next: None, patience, guesses: 0 }
    }
    /// Goes the plain way, to compare with. Not for notes: it may take more patience.
    pub fn step_by_step(mut self) -> Self {
        self.is_ahead = false;
        self.chains.head.fill(0);
        self
    }
    /// There was a stored block of so many bytes, which ends here.
    pub fn stored(&mut self, size: usize, at: usize) {
        self.forget();
        if self.manner.parts && size == 0 {
            if self.is_ahead {
                self.chains.ahead.forget();
            } else {
                self.chains.head.fill(0);
            }
            (self.noted, self.end) = (at, self.bytes.len().min(at + PART));
        }
    }
    /// Whether it took no longer than it may.
    pub fn is_patient(&self) -> bool {
        self.patience != 0
    }
    /// Something else came than expected, or nobody knows what: what was found on the way there is of no use.
    fn forget(&mut self) {
        self.next = None;
    }

    const fn width(&self) -> usize {
        match self.manner.hash {
            Hash::Four => 4,
            _ => 3,
        }
    }
    /// Four bytes, or the last three.
    #[inline(always)]
    fn word(&self, at: usize) -> u32 {
        let bytes = self.bytes;
        if likely(at + 4 <= bytes.len()) {
            unsafe { load::<u32>(bytes.as_ptr().add(at)) }
        } else {
            u32::from(bytes[at]) | u32::from(bytes[at + 1]) << 8 | u32::from(bytes[at + 2]) << 16
        }
    }
    /// Of a place with at least `width()` bytes behind it.
    #[inline(always)]
    fn hash(&self, at: usize) -> usize {
        hash_of(self.manner.hash, self.word(at))
    }
    /// Puts everything before `end` into the chains.
    #[inline(always)]
    fn note_until(&mut self, end: usize) {
        let end_of_all = (self.end + 1).saturating_sub(self.width());
        for at in self.noted..end.min(end_of_all) {
            let last = &mut self.chains.head[self.hash(at)];
            let step = at as u32 + 1 - *last;
            *last = at as u32 + 1;
            // more than 65535 is the same as none, and so is the place 0 that was never set
            self.chains.before[at % WINDOW] = if step > 0xffff || step > at as u32 { 0 } else { step as u16 };
        }
        self.noted = self.noted.max(end);
    }
    /// How many bytes are the same, `most` at most.
    #[inline(always)]
    fn same(&self, a: usize, b: usize, most: usize) -> usize {
        let p = self.bytes.as_ptr();
        let mut n = 0;
        unsafe {
            if most >= 8 {
                let x = load::<u64>(p.add(a)) ^ load::<u64>(p.add(b));
                if x != 0 {
                    return x.trailing_zeros() as usize / 8;
                }
                n = 8;
                while n + 32 <= most {
                    let (x, y): (__m256i, __m256i) = (load(p.add(a + n)), load(p.add(b + n)));
                    let m = !_mm256_movemask_epi8(_mm256_cmpeq_epi8(x, y)) as u32;
                    if m != 0 {
                        return n + m.trailing_zeros() as usize;
                    }
                    n += 32;
                }
            }
            while n < most && *p.add(a + n) == *p.add(b + n) {
                n += 1;
            }
        }
        n
    }
    /// The longest match that is longer than `least`, which is 2 or more: where it is, and its length. As zlib looks for it.
    fn longest(&mut self, at: usize, least: usize) -> Option<(usize, usize)> {
        if self.is_ahead {
            return self.longest_ahead(at, least);
        }
        self.note_until(at);
        let left = self.end.saturating_sub(at);
        let m = self.manner;
        let most = left.min(LONGEST);
        if left < self.width() || least >= most {
            return None;
        }
        if m.slow {
            return self.longest_slowly(at, least, most);
        }
        let nice = usize::from(m.nice).min(most);
        let before = |x: usize| usize::from(self.chains.before[x % WINDOW]);
        // plus 1
        let mut place = self.chains.head[self.hash(at)] as usize;
        // what has been noted while looking ahead is not there yet
        while place > at {
            let step = before(place - 1);
            if step == 0 {
                return None;
            }
            place -= step;
            self.patience = self.patience.saturating_sub(1);
        }
        let mut candidate = place.wrapping_sub(1);
        let farthest = m.farthest();
        if place == 0 || candidate < self.first || at - candidate > farthest {
            return None;
        }
        // all others have to be nearer than that
        let lowest = if at < farthest { self.first } else { at - farthest + 1 };
        let chain = u64::from(if least >= usize::from(m.good) { m.chain >> 2 } else { m.chain }).min(self.patience);
        // A longer one has the same byte behind as many as are the same now. That and three before tell most of them apart.
        let p = self.bytes.as_ptr();
        let wanted = |best: usize| match best {
            2 => (0, self.word(at), 0xff_ffff),
            _ => (best - 3, unsafe { load::<u32>(p.add(at + best - 3)) }, !0),
        };
        let (mut best, mut found) = (least, None);
        let (mut offset, mut word, mut mask) = wanted(best);
        let mut left = chain;
        while left != 0 {
            left -= 1;
            // it ends before `at + most`, and the candidate lies before `at`
            let x = unsafe { load::<u32>(p.add(candidate + offset)) };
            if (x ^ word) & mask == 0 {
                let n = self.same(candidate, at, most);
                if n > best {
                    (best, found) = (n, Some(candidate));
                    if n >= nice {
                        break;
                    }
                    (offset, word, mask) = wanted(best);
                } else if m.hasty && n >= 8 && self.same(candidate + best - 7, at + best - 7, 8) == 8 {
                    break;
                }
            }
            let step = before(candidate);
            if step == 0 || candidate < lowest + step {
                break;
            }
            candidate -= step;
        }
        self.patience -= chain - left;
        found.map(|from| (from, best))
    }
    /// The same with fewer steps, if all places are known in advance. A longer match has more bytes in common than the hash knows of, so
    /// only places with the same four or six bytes have to be looked at. Their numbers in the packer's chain tell whether it would have
    /// come so far.
    fn longest_ahead(&mut self, at: usize, least: usize) -> Option<(usize, usize)> {
        let m = self.manner;
        let left = self.end.saturating_sub(at);
        let most = left.min(LONGEST);
        if left < self.width() || least >= most || self.patience == 0 {
            return None;
        }
        while self.noted <= at {
            let end = (self.noted + STRETCH).min(self.end);
            self.chains.ahead.prepare(self.bytes, self.noted, end, self.end, m.hash);
            self.noted = end;
        }
        let (p, places) = (self.bytes.as_ptr(), &self.chains.ahead.places);
        let here = places[at % RING];
        let farthest = m.farthest();
        // The first one that the packer looks at. All others have to be nearer than `farthest`, only that one may be as far away.
        let candidate = at.checked_sub(here.before.into()).filter(|x| *x >= self.first)?;
        if here.before == 0 || at - candidate > farthest {
            return None;
        }
        let lowest = if at < farthest { self.first } else { candidate.min(at - farthest + 1) };
        let chain = if least >= usize::from(m.good) { m.chain >> 2 } else { m.chain };
        let nice = usize::from(m.nice).min(most);
        let (mut looked, mut best, mut found) = (0, least.max(3), None);
        if most > best {
            let word = self.word(at);
            let mut with_six = best >= 5;
            let (mut x, mut step) = (at, if with_six { here.six } else { here.four });
            while step != 0 && x >= lowest + usize::from(step) {
                x -= usize::from(step);
                looked += 1;
                let there = places[x % RING];
                step = if with_six { there.six } else { there.four };
                // Others have the same hash. All these are in the packer's chain, too. `at` has more than `best` bytes, and `x` is before it.
                let (a, b) = unsafe { (load::<u32>(p.add(x)), load::<u32>(p.add(x + best - 3))) };
                if a != word {
                    continue;
                }
                if here.number.wrapping_sub(there.number) > chain {
                    break;
                }
                if b == unsafe { load::<u32>(p.add(at + best - 3)) } {
                    let n = self.same(x, at, most);
                    if n > best {
                        (best, found) = (n, Some(x));
                        if n >= nice {
                            break;
                        }
                        if best >= 5 && !with_six {
                            // with only five in common it is not in the other chain itself
                            with_six = true;
                            (x, step) = if best == 5 { (at, here.six) } else { (x, there.six) };
                        }
                    }
                }
            }
        }
        if found.is_none() && least < 3 {
            // the first place with three bytes in common, if there is one
            let (mut x, mut left) = (candidate, chain);
            let word = self.word(at) & 0xff_ffff;
            loop {
                looked += 1;
                if self.word(x) & 0xff_ffff == word {
                    (best, found) = (3, Some(x));
                    break;
                }
                let step = usize::from(places[x % RING].before);
                left -= 1;
                if left == 0 || step == 0 || x < lowest + step {
                    break;
                }
                x -= step;
            }
        }
        self.patience = self.patience.saturating_sub(looked);
        found.map(|from| (from, best))
    }
    /// The same as zlib-ng does it at its highest level: along the chain of whichever part of the match goes back the farthest, as that
    /// one has the fewest places. All numbers of places are plus 1 here, 0 is none.
    fn longest_slowly(&mut self, at: usize, least: usize, most: usize) -> Option<(usize, usize)> {
        let (m, p) = (self.manner, self.bytes.as_ptr());
        if most < 4 {
            return None;
        }
        // Matches end before `at + most`, and nothing after `at` is in the chains.
        let head = |x: usize| self.chains.head[self.hash(x)] as usize;
        let before = |place: usize| match usize::from(self.chains.before[(place - 1) % WINDOW]) {
            0 => 0,
            step => place - step,
        };
        let limit = (at + 1).saturating_sub(m.farthest()).max(1);
        let mut place = head(at);
        if place < limit || place <= self.first {
            return None;
        }
        let mut chain = if least >= usize::from(m.good) { m.chain >> 2 } else { m.chain };
        // where in the match the chain belongs to
        let mut offset = 0;
        let mut looked = 0u64;
        if least >= 3 {
            for i in 1..least - 1 {
                let x = head(at + i);
                if x < place {
                    (place, offset) = (x, i);
                }
            }
            looked += least as u64;
        }
        let (mut best, mut found) = (least, None);
        while place > limit + offset && looked < self.patience {
            looked += 1;
            let from = place - 1 - offset;
            // the last byte that makes it longer tells most of them apart
            if unsafe { *p.add(from + best) == *p.add(at + best) } {
                let n = self.same(from, at, most);
                if n > best {
                    (best, found) = (n, Some(from));
                    if n >= most || n >= usize::from(m.nice) {
                        break;
                    }
                    if n > 3 && from + n < at {
                        looked += n as u64;
                        (place, offset) = (from + 1, 0);
                        for i in 0..=n - 3 {
                            let x = before(from + 1 + i);
                            if x < place {
                                (place, offset) = (x, i);
                                if x <= limit + i {
                                    break;
                                }
                            }
                        }
                        if place > limit + offset {
                            let x = head(at + n - 4);
                            if x < place {
                                (place, offset) = (x, n - 4);
                            }
                        }
                        continue;
                    }
                }
            }
            chain -= 1;
            if chain == 0 {
                break;
            }
            place = before(place);
        }
        self.patience = self.patience.saturating_sub(looked);
        found.map(|from| (from, best))
    }

    /// What comes at `at`, where the token before has ended.
    pub fn guess(&mut self, at: usize) -> Token {
        self.guesses = self.guesses.wrapping_add(1);
        if self.guesses % 4096 == 0 {
            cancel_point();
        }
        let token =
            |from: usize, at: usize, length: usize| Token { length: length as u16, distance: (at - from) as u16 };
        match self.manner.parse {
            Parse::Fast => match self.longest(at, 2) {
                Some((from, length)) if length >= usize::from(self.manner.least) => token(from, at, length),
                _ => Token::BYTE,
            },
            Parse::Lazy => {
                let now = match self.next.take() {
                    Some(x) => Some((x.from, x.length)),
                    // a short one that is far away takes more room than three bytes
                    None => self.longest(at, 2).filter(|(from, length)| {
                        *length >= usize::from(self.manner.least).max(3)
                            && (*length > 3 || at - from <= usize::from(self.manner.near))
                    }),
                };
                let Some((from, length)) = now else { return Token::BYTE };
                if length < usize::from(self.manner.lazy)
                    && let Some((from, length)) = self.longest(at + 1, length)
                {
                    self.next = Some(Match { from, at: at + 1, length });
                    return Token::BYTE;
                }
                token(from, at, length)
            }
            Parse::Runs => {
                let most = (self.bytes.len() - at).min(LONGEST);
                let n = if at > 0 { self.same(at - 1, at, most) } else { 0 };
                if n >= 3 { token(at - 1, at, n) } else { Token::BYTE }
            }
            Parse::Bytes => Token::BYTE,
            Parse::Medium => {
                let mut now = self.next.take().unwrap_or_else(|| self.medium(at));
                loop {
                    let end = now.at + now.length;
                    self.skip_inside(&now);
                    let mut next = (self.end - at > 262).then(|| self.medium(end));
                    if let Some(next) = &mut next {
                        self.shift(&mut now, next);
                        if next.length == 3 && next.at - next.from > usize::from(self.manner.near) {
                            next.length = 1;
                        }
                    }
                    self.next = next;
                    // it can be that the next one has taken its place altogether
                    match self.next.take_if(|_| now.length == 0) {
                        Some(x) => now = x,
                        None => break,
                    }
                }
                if now.length < 3 { Token::BYTE } else { token(now.from, now.at, now.length) }
            }
        }
    }
    /// The token was as expected, or else has come instead.
    pub fn settle(&mut self, at: usize, token: Token, expected: bool) {
        if !expected {
            self.forget();
        }
        if self.manner.parse == Parse::Fast && token.length > self.manner.lazy.max(1) {
            self.note_until(at + 1);
            self.noted = self.noted.max(at + usize::from(token.length) - usize::from(self.manner.last));
        }
    }

    // ---- zlib-ng

    /// A byte if there is no match that is long enough.
    fn medium(&mut self, at: usize) -> Match {
        match self.longest(at, 2) {
            Some((from, length)) if length >= usize::from(self.manner.least) => Match { from, at, length },
            _ => Match { from: 0, at, length: 1 },
        }
    }
    /// Only the last place inside a very long match is remembered.
    fn skip_inside(&mut self, x: &Match) {
        if x.length > 16 * usize::from(self.manner.lazy) {
            self.note_until(x.at + 1);
            self.noted = self.noted.max(x.at + x.length - 1);
        }
    }
    /// Lets the next match begin earlier, if nothing but a byte is left of the one before then (`fizzle_matches`).
    fn shift(&self, now: &mut Match, next: &mut Match) {
        if next.length < 3 || now.length <= 1 || now.length > 1 + next.from || now.length > 1 + next.at {
            return;
        }
        let is_intel = self.manner.hash != Hash::Four;
        if is_intel && next.from + next.length >= now.at {
            return;
        }
        let r = self.bytes;
        if r[next.from + 1 - now.length] != r[next.at + 1 - now.length] {
            return;
        }
        let limit = next.at.saturating_sub(self.manner.farthest());
        let first = usize::from(!is_intel);
        let (mut from, mut at, mut length, mut left) = (next.from, next.at, next.length, now.length);
        while from > first && r[from - 1] == r[at - 1] && left >= 1 && at > limit && length < 256 {
            (from, at, length, left) = (from - 1, at - 1, length + 1, left - 1);
        }
        if left != now.length && left <= 1 {
            now.length = left;
            *next = Match { from, at, length };
        }
    }
}
