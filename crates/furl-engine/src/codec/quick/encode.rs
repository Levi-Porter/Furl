use core::arch::x86_64::*;

use super::lists::{BREAK, INSIDE, encode_list, list_space};
use super::search::{Finder, Sink, search};
use super::*;
use crate::base::{SLACK, likely, load, store};

const FINDER_BITS: i32 = 15;
type OurFinder = Finder<FINDER_BITS, { 32 - FINDER_BITS }>;

const TOKEN_CONTEXTS: usize = 4;

/// What a segment is taken apart to.
struct Parts {
    literals: *mut u8,
    places: *mut u16,
    tokens: *mut u8,
    classes: *mut u8,
    more_literals: *mut u8, // rests of long lengths
    more_length: *mut u8,
    bits: *mut u8, // of the distances
    literal_count: usize,
    token_count: usize,
    class_count: usize,
    held: u64, // bits that do not fill a byte yet
    held_bits: u32,
}
#[inline(always)]
unsafe fn add_rest(to: *mut u8, rest: u32) -> *mut u8 {
    if likely(rest < LONG_REST) {
        *to = rest as u8;
        to.add(1)
    } else {
        *to = LONG_REST as u8;
        store(to.add(1), rest);
        to.add(4)
    }
}
impl Sink for Parts {
    #[inline(always)]
    unsafe fn add_literals(&mut self, from: *const u8, n: usize) {
        let to = self.literals.add(self.literal_count);
        let place = self.places.add(self.literal_count);
        let mut i = 0;
        loop {
            store(to.add(i), load::<__m128i>(from.add(i)));
            store(place.add(i).cast(), _mm256_set1_epi16(INSIDE as i16));
            i += 16;
            if i >= n {
                break;
            }
        }
        *place = BREAK;
        self.literal_count += n;
    }
    #[inline(always)]
    unsafe fn add(&mut self, from: *const u8, n: u32, length: u32, distance: u32, source: u32) {
        self.add_literals(from, n as usize);
        let g = GROUPS.get_unchecked(source as usize);
        let (literals, lengths, shortest) = (u32::from(g.literals), u32::from(g.lengths), u32::from(g.shortest));
        let l = n.min(literals - 1);
        let m = (length - shortest).min(lengths - 1);
        *self.tokens.add(self.token_count) = (u32::from(g.first) + m * literals + l) as u8;
        self.token_count += 1;
        if l == literals - 1 {
            self.more_literals = add_rest(self.more_literals, n - l);
        }
        if m == lengths - 1 {
            self.more_length = add_rest(self.more_length, length - shortest - m);
        }
        if source == NEW {
            let c = distance_class(distance);
            *self.classes.add(self.class_count) = c as u8;
            self.class_count += 1;
            let class = DISTANCES.get_unchecked(c as usize);
            self.held |= u64::from((distance - class.base) >> 2) << self.held_bits;
            self.held_bits += class.bits;
            store(self.bits, self.held);
            self.bits = self.bits.add((self.held_bits >> 3) as usize);
            self.held >>= self.held_bits & !7;
            self.held_bits &= 7;
        }
    }
}

unsafe fn put_number(mut to: *mut u8, mut v: usize) -> *mut u8 {
    while v >= 128 {
        *to = v as u8 | 128;
        to = to.add(1);
        v >>= 7;
    }
    *to = v as u8;
    to.add(1)
}

/// Codes input[0, n), n <= MAX_BLOCK, into out. Returns the size, or 0 when the block does not shrink.
///
/// # Safety
/// `input` can be read SLACK bytes past its end, and `out` has bound(n) bytes.
pub unsafe fn encode(input: *const u8, n: usize, out: *mut u8, ws: &mut Workspace) -> usize {
    if !(64..=MAX_BLOCK).contains(&n) {
        return 0;
    }
    ws.finder.resize(OurFinder::ENTRIES);
    // a sequence covers at least two bytes and has at most 18 bits of a distance
    const LITERALS: usize = SEGMENT + SLACK;
    const MOST: usize = SEGMENT / 2 + SLACK;
    ws.parts.resize(3 * LITERALS + 7 * MOST);
    let mut f = OurFinder::new(input, ws.finder.mut_ptr());
    let mut to = out;
    let mut begin = 0;
    while begin < n {
        let end = n.min(begin + SEGMENT);
        let places = ws.parts.mut_ptr();
        let literals = places.add(2 * LITERALS);
        let tokens = literals.add(LITERALS);
        let classes = tokens.add(MOST);
        let more_literals = classes.add(MOST);
        let more_length = more_literals.add(MOST);
        let bits = more_length.add(MOST);
        let mut p = Parts {
            literals,
            places: places.cast(),
            tokens,
            classes,
            more_literals,
            more_length,
            bits,
            literal_count: 0,
            token_count: 0,
            class_count: 0,
            held: 0,
            held_bits: 0,
        };
        search(&mut f, begin, end, &mut p);
        let literal_rests = p.more_literals.offset_from(more_literals) as usize;
        let length_rests = p.more_length.offset_from(more_length) as usize;
        let bits_size = p.bits.offset_from(bits) as usize + usize::from(p.held_bits != 0);
        let listed = p.token_count + p.literal_count + p.class_count + literal_rests + length_rests;
        if to.offset_from(out) as usize + list_space(listed) + bits_size + 32 > bound(n) {
            return 0;
        }
        for x in [p.token_count, p.literal_count, p.class_count, literal_rests, length_rests, bits_size] {
            to = put_number(to, x);
        }
        let none = core::ptr::null();
        to = to.add(encode_list(tokens, p.token_count, none, TOKEN_CONTEXTS, to, &mut ws.pairs));
        to = to.add(encode_list(more_literals, literal_rests, none, 1, to, &mut ws.pairs));
        to = to.add(encode_list(more_length, length_rests, none, 1, to, &mut ws.pairs));
        to = to.add(encode_list(literals, p.literal_count, p.places, lists::MAX_CONTEXTS, to, &mut ws.pairs));
        to = to.add(encode_list(classes, p.class_count, none, 1, to, &mut ws.pairs));
        core::ptr::copy_nonoverlapping(bits, to, bits_size);
        to = to.add(bits_size);
        begin += SEGMENT;
    }
    let size = to.offset_from(out) as usize;
    if size < n { size } else { 0 }
}
