//! Text in UTF-16 becomes UTF-8: half the bytes, and the same words and contexts as in all other text.
//!
//! Windows and its programs write UTF-16 in scripts, setup files, logs and exported tables. A piece of an archive may
//! hold several files of any kind, and begin in the middle of a letter. So the result says in front which stretches of
//! it are which: how many there are, then for each one how many bytes stay as they are and how many letters follow
//! them. What comes behind the last one stays as it is, too.
use core::arch::x86_64::*;

use crate::base::bytes::ByteReader;
use crate::base::heap::Roomy;
use crate::base::{likely, load, store};

const WINDOW: usize = 16; // letters looked at together, 32 bytes
const MARK: u32 = 0xfeff; // what files in UTF-16 begin with
const TWO_BYTES: u32 = 0x800; // letters from here on take three bytes

/// Largest output of `narrow()` for n bytes.
pub const fn narrow_bound(n: usize) -> usize {
    2 * n + 64
}

/// Letters that mostly stand for themselves: Latin, Greek, Cyrillic, Hebrew, Arabic, and white space. Two bytes of
/// ordinary text are never one of them.
#[inline(always)]
fn is_letter(u: u32) -> bool {
    u < TWO_BYTES && (u >= 0x20 || matches!(u, 9 | 10 | 13))
}
/// The same for a window: two bits for each one.
#[inline(always)]
unsafe fn letters_at(p: *const u8) -> u32 {
    let v: __m256i = load(p);
    let at_least = |least: i16| _mm256_cmpeq_epi16(_mm256_max_epu16(v, _mm256_set1_epi16(least)), v);
    let is = |u: i16| _mm256_cmpeq_epi16(v, _mm256_set1_epi16(u));
    let white = _mm256_or_si256(is(9), _mm256_or_si256(is(10), is(13)));
    let letters = _mm256_andnot_si256(at_least(TWO_BYTES as i16), _mm256_or_si256(at_least(0x20), white));
    _mm256_movemask_epi8(letters) as u32
}

/// Lists the stretches: bytes before, letters.
unsafe fn find_runs(input: &[u8], runs: &mut Vec<u32>) {
    runs.clear();
    let (p, n) = (input.as_ptr(), input.len());
    let unit = |i: usize| u32::from(load::<u16>(p.add(i)));
    let mut done = 0;
    let mut i = 0;
    while i + 2 * WINDOW <= n {
        let mut letters = letters_at(p.add(i));
        if unit(i) == MARK {
            letters |= 3;
        }
        if !letters != 0 {
            i += 1;
            continue;
        }
        // Another one now and then does no harm: a letter of some other script, or the mark of the next file.
        let mut end = i + 2 * WINDOW;
        while end + 2 * WINDOW <= n && letters_at(p.add(end)).count_ones() >= 24 {
            end += 2 * WINDOW;
        }
        while end + 2 <= n && is_letter(unit(end)) {
            end += 2;
        }
        while !is_letter(unit(end - 2)) {
            end -= 2; // the window at the beginning is full of them
        }
        runs.add((i - done) as u32);
        runs.add(((end - i) / 2) as u32);
        i = end;
        done = end;
    }
}

struct Out(*mut u8);
impl Out {
    #[inline(always)]
    unsafe fn byte(&mut self, b: u32) {
        *self.0 = b as u8;
        self.0 = self.0.add(1);
    }
    #[inline(always)]
    unsafe fn letter(&mut self, u: u32) {
        if u < 0x80 {
            self.byte(u);
        } else if u < TWO_BYTES {
            self.byte(0xc0 | u >> 6);
            self.byte(0x80 | (u & 0x3f));
        } else {
            self.byte(0xe0 | u >> 12);
            self.byte(0x80 | (u >> 6 & 0x3f));
            self.byte(0x80 | (u & 0x3f));
        }
    }
    unsafe fn number(&mut self, mut v: usize) {
        while v >= 0x80 {
            self.byte(v as u32 | 0x80);
            v >>= 7;
        }
        self.byte(v as u32);
    }
}

/// Returns the size of the result, or 0 if there is no UTF-16 in it or nothing to gain. `runs` is working space.
///
/// # Safety
/// `input` can be read SLACK bytes past its end, and `out` has narrow_bound() bytes and SLACK more.
pub unsafe fn narrow(input: &[u8], out: *mut u8, runs: &mut Vec<u32>) -> usize {
    find_runs(input, runs);
    if runs.is_empty() {
        return 0;
    }
    let mut to = Out(out);
    to.number(runs.len() / 2);
    for n in runs.iter() {
        to.number(*n as usize);
    }
    let mut p = input.as_ptr();
    for run in runs.as_chunks::<2>().0 {
        let plain = run[0] as usize;
        core::ptr::copy_nonoverlapping(p, to.0, plain);
        to.0 = to.0.add(plain);
        p = p.add(plain);
        let mut left = run[1] as usize;
        while left >= WINDOW {
            let v: __m256i = load(p);
            if likely(_mm256_testz_si256(v, _mm256_set1_epi16(0xff80u16 as i16)) != 0) {
                let bytes = _mm256_permute4x64_epi64::<0b1000>(_mm256_packus_epi16(v, v));
                store(to.0, _mm256_castsi256_si128(bytes));
                to.0 = to.0.add(WINDOW);
            } else {
                for i in 0..WINDOW {
                    to.letter(u32::from(load::<u16>(p.add(2 * i))));
                }
            }
            left -= WINDOW;
            p = p.add(2 * WINDOW);
        }
        for _ in 0..left {
            to.letter(u32::from(load::<u16>(p)));
            p = p.add(2);
        }
    }
    let rest = input.as_ptr().add(input.len()).offset_from(p) as usize;
    core::ptr::copy_nonoverlapping(p, to.0, rest);
    let size = to.0.offset_from(out) as usize + rest;
    if size < input.len() { size } else { 0 }
}

/// Fills all of `out` and never writes past it; false when damaged.
pub fn widen(input: &[u8], out: &mut [u8]) -> bool {
    let (mut lengths, mut content) = (ByteReader::new(input), ByteReader::new(input));
    let runs = lengths.number_up_to(input.len() as u64);
    content.number();
    for _ in 0..2 * runs {
        content.number();
        if !content.ok() {
            break;
        }
    }
    if !content.ok() {
        return false;
    }
    let mut from = content.rest();
    let mut out = out;
    for _ in 0..runs {
        let (plain, letters) = (lengths.number(), lengths.number());
        if plain > from.len() as u64 || plain > out.len() as u64 {
            return false;
        }
        let plain = plain as usize;
        out[..plain].copy_from_slice(&from[..plain]);
        from = &from[plain..];
        out = &mut out[plain..];
        if letters > out.len() as u64 / 2 {
            return false;
        }
        let mut n = letters as usize;
        while n != 0 {
            if n >= WINDOW && from.len() >= WINDOW {
                unsafe {
                    let v: __m128i = load(from.as_ptr());
                    if likely(_mm_movemask_epi8(v) == 0) {
                        store(out.as_mut_ptr(), _mm256_cvtepu8_epi16(v));
                        from = &from[WINDOW..];
                        out = &mut out[2 * WINDOW..];
                        n -= WINDOW;
                        continue;
                    }
                }
            }
            let at = |i: usize| u32::from(from[i]);
            let size = match from.first() {
                None | Some(0..0x80) => 1,
                Some(0x80..0xe0) => 2,
                Some(_) => 3,
            };
            if from.len() < size {
                return false;
            }
            let u = match size {
                1 => at(0),
                2 => (at(0) & 0x1f) << 6 | (at(1) & 0x3f),
                _ => (at(0) & 0x0f) << 12 | (at(1) & 0x3f) << 6 | (at(2) & 0x3f),
            };
            out[..2].copy_from_slice(&(u as u16).to_le_bytes());
            from = &from[size..];
            out = &mut out[2..];
            n -= 1;
        }
    }
    if from.len() != out.len() {
        return false;
    }
    out.copy_from_slice(from);
    true
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::base::{Buffer, SLACK};

    #[test]
    fn wide_text_comes_back() {
        let wide = |s: &str| s.encode_utf16().flat_map(u16::to_le_bytes).collect::<Vec<u8>>();
        let mut mixed = b"plain text first, then ".to_vec();
        mixed.extend(wide("\u{feff}Ein längerer Text in UTF-16, γράμματα, и ещё немного букв.\r\n"));
        mixed.extend([0, 1, 2, 3, 0xff, 0xfe, 7]);
        mixed.extend(wide(&"and more of it, with a 語 in between\t".repeat(9)));
        for cut in 0..40 {
            let mut data = Buffer::copy_of(&mixed[cut..mixed.len() - cut]);
            data.clear_slack();
            let mut out = Buffer::with_size(narrow_bound(data.len()) + SLACK);
            let n = unsafe { narrow(&data, out.mut_ptr(), &mut Vec::new()) };
            assert!(n != 0 && n < data.len());
            let mut back = vec![0; data.len()];
            assert!(widen(&out[..n], &mut back));
            assert_eq!(back[..], data[..]);
            for size in [n / 2, n - 1] {
                assert!(!widen(&out[..size], &mut back));
            }
        }
    }
}
