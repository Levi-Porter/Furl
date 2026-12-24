//! Word substitution for text: frequent words become one- or two-byte codes before the block sort.
//!
//! Fewer symbols means less to sort, code and invert, and longer effective contexts, so text gets both smaller and
//! faster. The codes are byte values the text does not use (or hardly uses; those few are escaped).
//!
//! Rules of the token stream:
//!  * A word is a maximal run of ASCII letters and bytes >= 0x80, a separator what lies between two words. Whole words
//!    and separators of 2 to 16 bytes can be replaced.
//!  * `cap` before a token capitalises its first letter, `upper` all of it.
//!  * One space between two words is implied, i.e. not written, whenever at least one of the two is a token. Separator
//!    tokens stand for exactly their bytes.
//!  * `escape` makes the next byte literal.
use core::arch::x86_64::*;

use super::lzp::histogram;
use crate::base::heap::{self, Roomy};
use crate::base::pool::{Pool, Priority};
use crate::base::{Buffer, Plain, Res, SLACK, likely, load, log2_floor, store, unlikely};

pub const MAX_WORD: u32 = 16;

/// A word, zero padded.
#[derive(Clone, Copy)]
#[repr(C, align(16))]
struct Word([u8; 16]);
unsafe impl Plain for Word {}
impl Word {
    #[inline(always)]
    fn vec(&self) -> __m128i {
        unsafe { _mm_load_si128(self.0.as_ptr().cast()) }
    }
}
impl From<__m128i> for Word {
    #[inline(always)]
    fn from(v: __m128i) -> Self {
        let mut w = Word([0; 16]);
        unsafe { _mm_store_si128(w.0.as_mut_ptr().cast(), v) };
        w
    }
}

const COUNTER_BITS: u32 = 13;
/// Largest stretch that a `WordCounter` takes: its list of words stays in the L1 cache.
pub const MOST: usize = 16 * 1024;

/// Approximate word frequencies of a sample of the text. Parts are counted independently, then merged in order.
pub struct WordCounter {
    keys: Buffer<Word>, // zero padded, case folded
    counts: Buffer<u32>,
    bytes: [u32; 256],
}
impl Default for WordCounter {
    fn default() -> Self {
        Self { keys: Buffer::new(), counts: Buffer::new(), bytes: [0; 256] }
    }
}

const fn is_letter(c: u8) -> bool {
    c >= 0x80 || (c | 0x20).wrapping_sub(b'a') < 26
}

#[inline(always)]
unsafe fn same(a: __m128i, b: __m128i) -> bool {
    _mm_movemask_epi8(_mm_cmpeq_epi8(a, b)) == 0xffff
}

#[inline(always)]
unsafe fn hash_word(w: __m128i) -> u32 {
    let (a, b) = (_mm_cvtsi128_si64(w) as u64, _mm_extract_epi64::<1>(w) as u64);
    (_mm_crc32_u64(_mm_crc32_u64(0x9E37_79B9, a), b) as u32).wrapping_mul(0x9E37_79B1)
}

/// Load at 16 - len for a mask of len leading bytes.
#[repr(align(16))]
struct MaskTable([u8; 32]);
static MASK: MaskTable = {
    let mut t = [0; 32];
    let mut i = 0;
    while i < 16 {
        t[i] = 0xff;
        i += 1;
    }
    MaskTable(t)
};

#[inline(always)]
unsafe fn has_zero(w: __m128i, len: u32) -> bool {
    _mm_movemask_epi8(_mm_cmpeq_epi8(w, _mm_setzero_si128())) as u32 & ((1 << len) - 1) != 0
}

#[inline(always)]
unsafe fn cut_out(p: *const u8, len: u32) -> __m128i {
    _mm_and_si128(load(p), load(MASK.0.as_ptr().add(16 - len as usize)))
}
/// A word cut out of the text in lower case, zero padded, and how it was: 0 as is, 1 capitalised, 2 all capitals.
#[inline(always)]
unsafe fn fold(p: *const u8, len: u32) -> (__m128i, u32) {
    let raw = cut_out(p, len);
    let upper = _mm_cmpgt_epi8(_mm_set1_epi8(-128 + 26), _mm_add_epi8(raw, _mm_set1_epi8((128 - b'A' as i32) as i8)));
    let up = _mm_movemask_epi8(upper) as u32;
    if likely(up == 0) {
        return (raw, 0);
    }
    let lower = _mm_or_si128(raw, _mm_and_si128(upper, _mm_set1_epi8(0x20)));
    if up == 1 {
        return (lower, 1);
    }
    if up == (1 << len) - 1 {
        return (lower, 2);
    }
    (raw, 0)
}

/// Bit i set when byte i of the 64 at p is a letter.
#[inline(always)]
unsafe fn letter_mask(p: *const u8) -> u64 {
    let half = |q: *const u8| {
        let v: __m256i = load(q);
        let x =
            _mm256_add_epi8(_mm256_or_si256(v, _mm256_set1_epi8(0x20)), _mm256_set1_epi8((128 - b'a' as i32) as i8));
        let ascii = _mm256_cmpgt_epi8(_mm256_set1_epi8(-128 + 26), x);
        u64::from(_mm256_movemask_epi8(_mm256_or_si256(ascii, v)) as u32)
    };
    half(p) | half(p.add(32)) << 32
}

/// Finds where letter runs begin and end inside one stretch of text.
#[repr(align(64))]
struct Scanner {
    edges: [core::mem::MaybeUninit<u32>; MOST + 80],
    carry: u64,
}
impl Scanner {
    #[inline(always)]
    fn new() -> Self {
        Self { edges: [const { core::mem::MaybeUninit::uninit() }; MOST + 80], carry: 0 }
    }
    /// Fills edges for text[begin, end) and returns how many there are; a run touching a stretch border continues in
    /// the next stretch. Positions alternate between "a word begins" and "a word ends", carried over from the
    /// previous stretch.
    #[inline(always)]
    unsafe fn scan(&mut self, text: *const u8, begin: usize, end: usize) -> usize {
        debug_assert!(end - begin <= MOST);
        let first: *mut u32 = self.edges.as_mut_ptr().cast();
        let mut e = first;
        let mut i = begin;
        while i < end {
            let mut m = letter_mask(text.add(i));
            if end - i < 64 {
                let inside = (1 << (end - i)) - 1;
                m &= inside;
                let mut x = (m ^ (m << 1 | self.carry)) & inside;
                self.carry = m >> (end - i - 1) & 1;
                while x != 0 {
                    *e = (i + x.trailing_zeros() as usize) as u32;
                    e = e.add(1);
                    x &= x - 1;
                }
                break;
            }
            let mut x = m ^ (m << 1 | self.carry);
            self.carry = m >> 63;
            let n = x.count_ones() as usize;
            // typical text has about 20 edges in 64 bytes: write in groups without testing each one
            let mut k = 0;
            while k < n {
                for j in 0..8 {
                    *e.add(k + j) = (i as u32).wrapping_add(_tzcnt_u64(x) as u32);
                    x = _blsr_u64(x);
                }
                k += 8;
            }
            e = e.add(n);
            i += 64;
        }
        e.offset_from(first) as usize
    }
    #[inline(always)]
    fn edges(&self) -> *const u32 {
        self.edges.as_ptr().cast()
    }
}

/// Does the text contain one of these bytes? `text` must be readable 31 bytes past its end.
unsafe fn contains_any(text: &[u8], set: &[u8]) -> bool {
    // bit h of row[l] says whether byte h << 4 | l is in the set, separately for the lower and the upper half
    let (mut low, mut high) = ([0u8; 16], [0u8; 16]);
    for c in set {
        let row = if *c < 0x80 { &mut low } else { &mut high };
        row[usize::from(c & 15)] |= 1 << (c >> 4 & 7);
    }
    let rows_low = _mm256_broadcastsi128_si256(load(low.as_ptr()));
    let rows_high = _mm256_broadcastsi128_si256(load(high.as_ptr()));
    let bit = _mm256_setr_epi8(
        1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32, 64, -128, 1, 2, 4, 8, 16, 32,
        64, -128,
    );
    let nibble = _mm256_set1_epi8(15);
    let n = text.len();
    let mut i = 0;
    while i < n {
        let v: __m256i = load(text.as_ptr().add(i));
        let (l, h) = (_mm256_and_si256(v, nibble), _mm256_and_si256(_mm256_srli_epi16::<4>(v), nibble));
        let row = _mm256_blendv_epi8(_mm256_shuffle_epi8(rows_low, l), _mm256_shuffle_epi8(rows_high, l), v);
        let hit = _mm256_cmpeq_epi8(_mm256_and_si256(row, _mm256_shuffle_epi8(bit, h)), _mm256_setzero_si256());
        let mut m = !(_mm256_movemask_epi8(hit) as u32);
        if n - i < 32 {
            m &= (1 << (n - i)) - 1;
        }
        if m != 0 {
            return true;
        }
        i += 32;
    }
    false
}

#[inline(always)]
unsafe fn copy_short(to: *mut u8, from: *const u8, len: usize) {
    store(to, load::<__m256i>(from));
    if unlikely(len > 32) {
        core::ptr::copy_nonoverlapping(from.add(32), to.add(32), len - 32);
    }
}

impl WordCounter {
    /// Adds up to MOST bytes. `separators`: count what lies between words, too.
    ///
    /// # Safety
    /// `text` can be read SLACK bytes past its end.
    pub unsafe fn add(&mut self, text: &[u8], separators: bool) {
        assert!(text.len() <= MOST);
        if self.keys.is_empty() {
            self.keys.resize(1 << COUNTER_BITS);
            self.counts.resize(1 << COUNTER_BITS);
            self.keys.fill_with_zeros();
            self.counts.fill_with_zeros();
        }
        for (sum, n) in self.bytes.iter_mut().zip(histogram(text)) {
            *sum += n;
        }
        let keys = self.keys.mut_ptr();
        let counts = self.counts.mut_ptr();
        let note = |word: __m128i| {
            let a = (hash_word(word) >> (32 - COUNTER_BITS)) as usize;
            let b = a ^ 1;
            if likely(same((*keys.add(a)).vec(), word)) {
                *counts.add(a) += 1;
            } else if same((*keys.add(b)).vec(), word) {
                *counts.add(b) += 1;
            } else {
                // take the weaker place once it has been worn down
                let w = if *counts.add(a) <= *counts.add(b) { a } else { b };
                if *counts.add(w) > 1 {
                    *counts.add(w) -= 1;
                } else {
                    *keys.add(w) = word.into();
                    *counts.add(w) = 1;
                }
            }
        };
        let t = text.as_ptr();
        let mut scanner = Scanner::new();
        let n = scanner.scan(t, 0, text.len());
        let e = scanner.edges();
        // edges alternate: a word begins at the even ones and a separator at the odd ones
        let mut k = 0;
        while k + 2 <= n {
            let len = *e.add(k + 1) - *e.add(k);
            if len.wrapping_sub(2) <= MAX_WORD - 2 {
                note(fold(t.add(*e.add(k) as usize), len).0);
            }
            k += 2;
        }
        if !separators {
            return;
        }
        let mut k = 1;
        while k + 2 <= n {
            let len = *e.add(k + 1) - *e.add(k);
            if len.wrapping_sub(2) <= MAX_WORD - 2 {
                let w = cut_out(t.add(*e.add(k) as usize), len);
                if !has_zero(w, len) {
                    note(w); // padding with zeros would make those ambiguous
                }
            }
            k += 2;
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, PartialOrd, Ord)]
enum Kind {
    Other,
    Letter,
    Token1,
    Token2,
    Cap,
    Upper,
    Escape,
}
const SPECIAL: usize = 3; // cap, upper, escape

pub struct Dictionary {
    codes: Vec<u8>,     // code bytes: cap, upper, escape, single codes, then leads
    single: usize,      // how many words have one-byte codes
    text: Buffer<Word>, // the words, zero padded, one-byte codes first
    len: Vec<u8>,
    shape: Vec<u8>,  // length, and in the top bit whether it is a word rather than a separator
    code: Vec<u32>,  // code bytes in the low half, code length above
    table: Vec<u16>, // hash -> word index + 1
    table_shift: u32,
    kind: [Kind; 256],
    base: [u16; 256], // word index of a one-byte code, or of a lead's first word
}
impl Default for Dictionary {
    fn default() -> Self {
        Self {
            codes: Vec::new(),
            single: 0,
            text: Buffer::new(),
            len: Vec::new(),
            shape: Vec::new(),
            code: Vec::new(),
            table: Vec::new(),
            table_shift: 0,
            kind: [Kind::Other; 256],
            base: [0; 256],
        }
    }
}

#[derive(Clone, Copy)]
struct Candidate {
    word: [u8; 16],
    count: u64,
    len: u32,
}

impl Dictionary {
    pub fn is_empty(&self) -> bool {
        self.len.is_empty()
    }
    pub fn word_count(&self) -> usize {
        self.len.len()
    }
    /// Largest output `encode()` can produce for n input bytes.
    pub const fn bound(n: usize) -> usize {
        2 * n + SLACK
    }

    /// Chooses codes and words. Every counted byte stands for `scale` bytes of text. Words have to occur `least` times
    /// to earn back their place. Empty when substitution would not pay.
    pub fn build(counts: &[WordCounter], scale: u32, least: u32, pool: &Pool) -> Res<Self> {
        let mut bytes = [0u64; 256];
        for c in counts {
            for (sum, n) in bytes.iter_mut().zip(c.bytes) {
                *sum += u64::from(n) * u64::from(scale);
            }
        }
        let total: u64 = bytes.iter().sum();
        if total == 0 {
            return Ok(Self::default());
        }
        let least = u64::from(least);
        // The place of a word in a counter depends on its hash alone, so ranges of places can be merged independently.
        const RANGES: usize = 64;
        const PLACES: usize = (1 << COUNTER_BITS) / RANGES;
        let mut merged: Vec<Vec<Candidate>> = vec![Vec::new(); RANGES];
        pool.each_of(&mut merged, Priority::Urgent, |r, out| {
            let mut found: Vec<([u8; 16], u64)> = Vec::new();
            for c in counts {
                let range = (r * PLACES).min(c.keys.len())..((r + 1) * PLACES).min(c.keys.len());
                for (word, n) in c.keys[range.clone()].iter().zip(&c.counts[range]) {
                    if *n >= 2 {
                        found.add((word.0, u64::from(*n) * u64::from(scale)));
                    }
                }
            }
            found.sort_unstable();
            for same in found.chunk_by(|a, b| a.0 == b.0) {
                let word = same[0].0;
                let len = word.iter().position(|c| *c == 0).unwrap_or(16) as u32;
                let count = same.iter().map(|x| x.1).sum::<u64>();
                if count >= least && count * u64::from(len).wrapping_sub(1) >= 6 * least {
                    out.add(Candidate { word, count, len });
                }
            }
            Ok(())
        })?;
        let mut all: Vec<Candidate> = heap::joined(&merged);

        // code bytes: the rarest values; a used one is acceptable while its escapes cost next to nothing
        let mut order: [u8; 256] = core::array::from_fn(|i| i as u8);
        order.sort_by_key(|b| bytes[usize::from(*b)]);
        let mut escaped = 0;
        let mut free = Vec::new();
        for b in order {
            escaped += bytes[usize::from(b)];
            if escaped > total / 4096 || free.len() == 128 {
                break;
            }
            free.push(b);
        }
        if free.len() < SPECIAL + 5 {
            return Ok(Self::default());
        }

        all.sort_unstable_by(|a, b| b.count.cmp(&a.count).then_with(|| a.word.cmp(&b.word)));
        let avail = free.len() - SPECIAL;
        // leads: as many as the words need, but always keep single codes for the most frequent ones
        let mut leads = 0;
        while leads < (avail * 5 / 8).min(64) && (avail - leads) + leads * 256 < all.len() {
            leads += 1;
        }
        let single = (avail - leads).min(all.len());
        all.truncate(single + leads * 256);
        if all.len() < 32 {
            return Ok(Self::default());
        }
        // does it shrink the text enough to be worth the disturbance?
        let saved = |(i, x): (usize, &Candidate)| x.count * u64::from(x.len - if i < single { 1 } else { 2 });
        if all.iter().enumerate().map(saved).sum::<u64>() < total / 8 {
            return Ok(Self::default());
        }
        // alphabetical order within the two-byte range keeps related words under one lead and the dictionary small
        all[single..].sort_unstable_by_key(|x| x.word);
        let leads = (all.len() - single).div_ceil(256);
        free.truncate(SPECIAL + single + leads);
        let mut d = Self { codes: free, single, ..Default::default() };
        d.text.resize(all.len());
        for (to, x) in d.text.iter_mut().zip(&all) {
            *to = Word(x.word);
        }
        d.len = all.iter().map(|x| x.len as u8).collect();
        d.assign_codes();
        d.index_words();
        Ok(d)
    }

    fn assign_codes(&mut self) {
        for c in 0..=255u8 {
            self.kind[usize::from(c)] = if is_letter(c) { Kind::Letter } else { Kind::Other };
        }
        for (i, kind) in [Kind::Cap, Kind::Upper, Kind::Escape].into_iter().enumerate() {
            self.kind[usize::from(self.codes[i])] = kind;
        }
        self.code.clear();
        self.shape.clear();
        for (i, len) in self.len.iter().enumerate() {
            self.shape.add(len | if is_letter(self.text[i].0[0]) { 0x80 } else { 0 });
            if i < self.single {
                let c = self.codes[SPECIAL + i];
                self.code.add(u32::from(c) | 1 << 16);
                self.kind[usize::from(c)] = Kind::Token1;
                self.base[usize::from(c)] = i as u16;
            } else {
                let k = i - self.single;
                let lead = self.codes[SPECIAL + self.single + (k >> 8)];
                self.code.add(u32::from(lead) | (k as u32 & 255) << 8 | 2 << 16);
                self.kind[usize::from(lead)] = Kind::Token2;
                self.base[usize::from(lead)] = (self.single + (k & !255)) as u16;
            }
        }
    }

    fn index_words(&mut self) {
        let bits = (log2_floor(self.len.len() as u32) + 2).max(8);
        self.table_shift = 32 - bits;
        self.table = heap::filled(0, 1 << bits);
        for i in 0..self.len.len() {
            let mut at = (unsafe { hash_word(self.text[i].vec()) } >> self.table_shift) as usize;
            while self.table[at] != 0 {
                at = (at + 1) & ((1 << bits) - 1);
            }
            self.table[at] = i as u16 + 1;
        }
    }

    /// Codes for separators make prose and light markup denser and a lot quicker to sort, but in program text they tear
    /// apart what belongs together. The decoder need not know.
    ///
    /// # Safety
    /// `text` can be read SLACK bytes past its end, and `out` has bound() bytes.
    pub unsafe fn encode(&self, text: &[u8], separators: bool, out: *mut u8) -> usize {
        // Escapes are rare; look once whether this text needs any and run the loop without them if not.
        match (contains_any(text, &self.codes), separators) {
            (true, true) => self.encode_impl::<true, true>(text, out),
            (true, false) => self.encode_impl::<true, false>(text, out),
            (false, true) => self.encode_impl::<false, true>(text, out),
            (false, false) => self.encode_impl::<false, false>(text, out),
        }
    }

    #[inline(always)]
    unsafe fn find(&self, w: __m128i) -> u32 {
        let mask = self.table.len() as u32 - 1;
        let (table, words) = (self.table.as_ptr(), self.text.ptr());
        let mut at = hash_word(w) >> self.table_shift;
        loop {
            let index = u32::from(*table.add(at as usize));
            if index == 0 || likely(same((*words.add(index as usize - 1)).vec(), w)) {
                return index;
            }
            at = (at + 1) & mask;
        }
    }

    unsafe fn encode_impl<const ESCAPES: bool, const SEPARATORS: bool>(&self, text: &[u8], out: *mut u8) -> usize {
        let t = text.as_ptr();
        let size = text.len();
        let esc = self.codes[2];
        let code = self.code.as_ptr();
        let space_is_plain = self.kind[usize::from(b' ')] == Kind::Other;
        let literal = |mut o: *mut u8, p: *const u8, len: usize| -> *mut u8 {
            if ESCAPES {
                for k in 0..len {
                    let c = *p.add(k);
                    if unlikely(self.kind[usize::from(c)] > Kind::Letter) {
                        *o = esc;
                        o = o.add(1);
                    }
                    *o = c;
                    o = o.add(1);
                }
                o
            } else {
                copy_short(o, p, len);
                o.add(len)
            }
        };
        let mut o = out;
        let mut scanner = Scanner::new();
        let mut done = 0usize; // everything before is written
        let mut prev = 0u32; // 0 none, 1 literal word, 2 token: what stands directly before `done`
        let mut word_at = 0usize; // where the word that is still open began
        let mut open = false;
        let mut begin = 0;
        while begin < size {
            let end = (begin + MOST).min(size);
            let n = scanner.scan(t, begin, end);
            let mut e = scanner.edges();
            let last = e.add(n);
            while e != last || (open && end == size) {
                if !open {
                    word_at = *e as usize;
                    e = e.add(1);
                    open = true;
                }
                let stop;
                if e != last {
                    stop = *e as usize;
                    e = e.add(1);
                } else if end == size {
                    stop = end;
                } else {
                    break; // continues in the next stretch
                }
                open = false;
                // what lies between the words
                let gap = word_at - done;
                let lone_space = (gap == 1) & (*t.add(done) == b' ') & space_is_plain;
                if SEPARATORS && gap.wrapping_sub(2) <= MAX_WORD as usize - 2 {
                    let w = cut_out(t.add(done), gap as u32);
                    let index = if has_zero(w, gap as u32) { 0 } else { self.find(w) };
                    if index == 0 {
                        o = literal(o, t.add(done), gap);
                    } else {
                        let code = *code.add(index as usize - 1);
                        store(o, code as u16);
                        o = o.add((code >> 16) as usize);
                    }
                } else {
                    o = literal(o, t.add(done), gap);
                }
                prev = if lone_space { prev } else { 0 };

                let p = t.add(word_at);
                let len = stop - word_at;
                let (mut index, mut flag) = (0, 0);
                if likely(len.wrapping_sub(2) <= MAX_WORD as usize - 2) {
                    let (word, f) = fold(p, len as u32);
                    flag = f;
                    index = self.find(word);
                }
                // one space between two words goes away when either is a token
                o = o.sub(usize::from((prev != 0) & ((prev == 2) | (index != 0))));
                if index != 0 {
                    let code = *code.add(index as usize - 1);
                    *o = self.codes[(flag.wrapping_sub(1) & 1) as usize];
                    o = o.add(usize::from(flag != 0));
                    store(o, code as u16);
                    o = o.add((code >> 16) as usize);
                    prev = 2;
                } else {
                    o = literal(o, p, len);
                    prev = 1;
                }
                done = stop;
                if stop == size {
                    break;
                }
            }
            begin += MOST;
        }
        o = literal(o, t.add(done), size - done);
        o.offset_from(out) as usize
    }

    /// Restores exactly `size` bytes and never writes past them; false when damaged.
    ///
    /// # Safety
    /// `out` has `size` bytes.
    pub unsafe fn decode(&self, tokens: &[u8], out: *mut u8, size: usize) -> bool {
        let mut x = Decoding {
            d: self,
            p: tokens.as_ptr(),
            end: tokens.as_ptr().add(tokens.len()),
            o: out,
            limit: out.add(size),
            prev: 0,
            flag: 0,
        };
        x.run::<true>() && x.run::<false>() && x.o == x.limit && x.flag == 0
    }

    /// Compact form for the archive: word count, code bytes, then columns: shared prefix lengths, rest lengths, rest
    /// texts.
    pub fn serialize(&self) -> Vec<u8> {
        let mut out = (self.len.len() as u16).to_le_bytes().to_vec();
        if self.len.is_empty() {
            return out;
        }
        out.push(self.codes.len() as u8);
        out.push(self.single as u8);
        out.extend(&self.codes);
        let (mut shared, mut lens, mut text) = (Vec::new(), Vec::new(), Vec::<u8>::new());
        for (i, len) in self.len.iter().enumerate() {
            let w = &self.text[i].0[..usize::from(*len)];
            let mut s = 0;
            if i > self.single {
                let before = &self.text[i - 1].0[..usize::from(self.len[i - 1])];
                s = w.iter().zip(before).take_while(|(a, b)| a == b).count();
            }
            shared.add(s as u8);
            lens.add((w.len() - s) as u8);
            text.add_all(&w[s..]);
        }
        out.add_each(shared);
        out.add_each(lens);
        out.add_each(text);
        out
    }

    /// None on malformed input. The result can only decode.
    pub fn parse(input: &[u8]) -> Option<Self> {
        let mut d = Self::default();
        let count = usize::from(u16::from_le_bytes(*input.first_chunk::<2>()?));
        if count == 0 {
            return (input.len() == 2).then_some(d);
        }
        let head = input.first_chunk::<4>()?;
        let (codes, single) = (usize::from(head[2]), usize::from(head[3]));
        if codes < SPECIAL + single || input.len() < 4 + codes + 2 * count {
            return None;
        }
        if count < single || count > single + (codes - SPECIAL - single) * 256 {
            return None;
        }
        let (code_bytes, rest) = input[4..].split_at(codes);
        let mut used = [false; 256];
        for c in code_bytes {
            if core::mem::replace(&mut used[usize::from(*c)], true) {
                return None;
            }
        }
        d.codes = code_bytes.to_vec();
        d.single = single;
        let (shared, rest) = rest.split_at(count);
        let (lens, mut text) = rest.split_at(count);
        d.text.resize(count);
        let mut before = Word([0; 16]);
        for i in 0..count {
            let (s, l) = (usize::from(shared[i]), usize::from(lens[i]));
            let most = d.len.last().map_or(0, |n| usize::from(*n));
            if s + l > MAX_WORD as usize || s + l == 0 || s > most || text.len() < l {
                return None;
            }
            before.0[s..].fill(0);
            before.0[s..s + l].copy_from_slice(&text[..l]);
            text = &text[l..];
            d.text[i] = before;
            d.len.add((s + l) as u8);
        }
        if !text.is_empty() {
            return None;
        }
        d.assign_codes();
        Some(d)
    }
}

struct Decoding<'a> {
    d: &'a Dictionary,
    p: *const u8,
    end: *const u8,
    o: *mut u8,
    limit: *mut u8,
    prev: u32, // 0 separator, 1 literal word, 2 token
    flag: u32, // pending capitalisation
}
impl Decoding<'_> {
    #[inline(always)]
    unsafe fn room(&self) -> usize {
        self.limit.offset_from(self.o) as usize
    }

    /// WIDE: there are at least 32 spare output bytes, so short copies may overshoot.
    #[inline(always)]
    unsafe fn token<const WIDE: bool>(&mut self, index: usize) -> bool {
        let shape = u32::from(*self.d.shape.as_ptr().add(index));
        let (len, is_word) = ((shape & 31) as usize, shape >> 7);
        let mut w = (*self.d.text.ptr().add(index)).vec();
        self.prev = if is_word != 0 { self.prev } else { 0 };
        if unlikely(self.flag != 0) {
            let up = _mm_and_si128(
                _mm_cmpgt_epi8(_mm_set1_epi8(-128 + 26), _mm_add_epi8(w, _mm_set1_epi8((128 - b'a' as i32) as i8))),
                _mm_set1_epi8(0x20),
            );
            w = _mm_sub_epi8(w, if self.flag == 1 { _mm_and_si128(up, _mm_cvtsi32_si128(0xff)) } else { up });
            self.flag = 0;
        }
        let space = usize::from(self.prev != 0);
        if WIDE {
            *self.o = b' ';
            self.o = self.o.add(space);
            store(self.o, w);
        } else {
            if self.room() < len + space {
                return false;
            }
            if space != 0 {
                *self.o = b' ';
                self.o = self.o.add(1);
            }
            core::ptr::copy_nonoverlapping(Word::from(w).0.as_ptr(), self.o, len);
        }
        self.o = self.o.add(len);
        self.prev = 2 * is_word;
        true
    }

    #[inline(always)]
    unsafe fn run<const WIDE: bool>(&mut self) -> bool {
        let count = self.d.len.len();
        while self.p < self.end {
            if WIDE && unlikely(self.room() < 32) {
                return true;
            }
            let c = *self.p;
            self.p = self.p.add(1);
            let kind = self.d.kind[usize::from(c)];
            if likely(kind == Kind::Token1) {
                if !self.token::<WIDE>(usize::from(self.d.base[usize::from(c)])) {
                    return false;
                }
            } else if kind == Kind::Token2 {
                if unlikely(self.p == self.end) {
                    return false;
                }
                let index = usize::from(self.d.base[usize::from(c)]) + usize::from(*self.p);
                self.p = self.p.add(1);
                if unlikely(index >= count) || !self.token::<WIDE>(index) {
                    return false;
                }
            } else if kind == Kind::Other {
                if !WIDE && self.o == self.limit {
                    return false;
                }
                *self.o = c;
                self.o = self.o.add(1);
                self.prev = 0;
            } else if kind == Kind::Letter {
                let space = usize::from(self.prev == 2);
                if !WIDE && self.room() < 1 + space {
                    return false;
                }
                *self.o = b' ';
                self.o = self.o.add(space);
                *self.o = c;
                self.o = self.o.add(1);
                self.prev = 1;
            } else if kind == Kind::Escape {
                if unlikely(self.p == self.end) {
                    return false;
                }
                let raw = *self.p;
                self.p = self.p.add(1);
                let letter = is_letter(raw);
                let space = letter && self.prev == 2;
                if self.room() < 1 + usize::from(space) {
                    return false;
                }
                if space {
                    *self.o = b' ';
                    self.o = self.o.add(1);
                }
                *self.o = raw;
                self.o = self.o.add(1);
                self.prev = u32::from(letter);
            } else {
                self.flag = if kind == Kind::Cap { 1 } else { 2 };
            }
        }
        true
    }
}
