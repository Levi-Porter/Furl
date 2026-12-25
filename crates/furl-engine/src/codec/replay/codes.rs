//! Huffman codes as zlib makes them. There are many codes that are equally good, and it takes exactly its way to get the same.
use super::foresight::Token;
use crate::base::store;

const MOST_SYMBOLS: usize = 286;
/// Of the lengths of codes themselves.
const ORDER: [usize; 19] = [16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15];

/// Bits, the first one in the lowest place.
pub struct BitWriter<'a> {
    out: &'a mut [u8],
    at: usize,
    bits: u64,
    count: u32,
    full: bool,
}
impl<'a> BitWriter<'a> {
    /// Goes on in the first byte, where `count` bits are there already.
    pub fn new(out: &'a mut [u8], bits: u8, count: u32) -> Self {
        Self { out, at: 0, bits: bits.into(), count, full: false }
    }
    /// n <= 32
    #[inline(always)]
    pub fn put(&mut self, v: u32, n: u32) {
        self.bits |= u64::from(v) << self.count;
        self.count += n;
        if self.count < 32 {
            return;
        }
        if self.at + 8 <= self.out.len() {
            unsafe { store(self.out.as_mut_ptr().add(self.at), self.bits) };
            self.at += 4;
            self.bits >>= 32;
            self.count -= 32;
        } else {
            self.put_slowly();
        }
    }
    #[cold]
    fn put_slowly(&mut self) {
        while self.count >= 8 {
            match self.out.get_mut(self.at) {
                Some(to) => *to = self.bits as u8,
                None => self.full = true,
            }
            self.at += 1;
            self.bits >>= 8;
            self.count -= 8;
        }
    }
    pub fn to_byte_border(&mut self) {
        self.count = self.count.next_multiple_of(8);
        self.put_slowly();
    }
    /// From a border on.
    pub fn bytes(&mut self, from: &[u8]) {
        self.put_slowly();
        match self.out.get_mut(self.at..self.at + from.len()) {
            Some(to) => to.copy_from_slice(from),
            None => self.full = true,
        }
        self.at += from.len();
    }
    /// How many bytes are complete. None if there was no room for them.
    pub fn finish(mut self) -> Option<usize> {
        self.put_slowly();
        (!self.full).then_some(self.at)
    }
    /// All bits so far.
    pub fn position(&self) -> usize {
        self.at * 8 + self.count as usize
    }
}

#[derive(Clone, Copy)]
pub struct Codes<const N: usize> {
    pub lengths: [u8; N],
    codes: [u16; N],
}
impl<const N: usize> Codes<N> {
    pub fn new(lengths: [u8; N]) -> Self {
        let (mut count, mut next) = ([0u32; 17], [0u32; 17]);
        lengths.iter().for_each(|l| count[usize::from(*l)] += 1);
        count[0] = 0;
        let mut code = 0;
        for b in 1..=16 {
            code = (code + count[b - 1]) << 1;
            next[b] = code;
        }
        let mut codes = [0; N];
        for (c, &l) in codes.iter_mut().zip(&lengths) {
            if l != 0 {
                *c = (next[usize::from(l)].reverse_bits() >> (32 - u32::from(l))) as u16;
                next[usize::from(l)] += 1;
            }
        }
        Self { lengths, codes }
    }
    /// False if this symbol has no code.
    #[inline(always)]
    pub fn put(&self, s: usize, to: &mut BitWriter) -> bool {
        to.put(self.codes[s].into(), self.lengths[s].into());
        self.lengths[s] != 0
    }
}

/// The lengths of codes for symbols that occur so often (`build_tree`), and the last symbol that has one. There are two at least.
fn lengths_for<const N: usize>(often: &[u32; N], longest: usize) -> ([u8; N], usize) {
    const NODES: usize = 2 * MOST_SYMBOLS + 1;
    let (mut frequency, mut parent) = ([0u32; NODES], [0u16; NODES]);
    let (mut depth, mut level) = ([0u8; NODES], [0u8; NODES]);
    // a heap from 1 on, and behind it, from the end on, all nodes in the order in which they were joined
    let mut heap = [0u16; NODES];
    let (mut size, mut done) = (0, NODES);
    let mut last = 0;
    for (n, &f) in often.iter().enumerate() {
        if f != 0 {
            size += 1;
            (heap[size], frequency[n], last) = (n as u16, f, n);
        }
    }
    while size < 2 {
        // what zlib does so that there is always a code
        let n = if size == 0 {
            0
        } else if last < 2 {
            last + 1
        } else {
            0
        };
        size += 1;
        (heap[size], frequency[n]) = (n as u16, 1);
        last = last.max(n);
    }
    let sift = |heap: &mut [u16; NODES], size: usize, frequency: &[u32; NODES], depth: &[u8; NODES], mut k: usize| {
        let smaller = |a: u16, b: u16| {
            let (a, b) = (usize::from(a), usize::from(b));
            frequency[a] < frequency[b] || (frequency[a] == frequency[b] && depth[a] <= depth[b])
        };
        let v = heap[k];
        let mut j = 2 * k;
        while j <= size {
            if j < size && smaller(heap[j + 1], heap[j]) {
                j += 1;
            }
            if smaller(v, heap[j]) {
                break;
            }
            heap[k] = heap[j];
            k = j;
            j *= 2;
        }
        heap[k] = v;
    };
    for k in (1..=size / 2).rev() {
        sift(&mut heap, size, &frequency, &depth, k);
    }
    let mut node = N;
    loop {
        let a = usize::from(heap[1]);
        heap[1] = heap[size];
        size -= 1;
        sift(&mut heap, size, &frequency, &depth, 1);
        let b = usize::from(heap[1]);
        done -= 2;
        (heap[done + 1], heap[done]) = (a as u16, b as u16);
        frequency[node] = frequency[a].wrapping_add(frequency[b]);
        depth[node] = depth[a].max(depth[b]).wrapping_add(1);
        (parent[a], parent[b]) = (node as u16, node as u16);
        heap[1] = node as u16;
        node += 1;
        sift(&mut heap, size, &frequency, &depth, 1);
        if size < 2 {
            break;
        }
    }
    done -= 1;
    heap[done] = heap[1];

    // `gen_bitlen`: codes that would be too long get shorter, for which others get longer
    let mut count = [0u32; 17];
    let mut over = 0i32;
    level[usize::from(heap[done])] = 0;
    for &n in &heap[done + 1..] {
        let n = usize::from(n);
        let mut bits = usize::from(level[usize::from(parent[n])]) + 1;
        if bits > longest {
            bits = longest;
            over += 1;
        }
        level[n] = bits as u8;
        if n < N {
            count[bits] += 1;
        }
    }
    if over > 0 {
        while over > 0 {
            let mut bits = longest - 1;
            while count[bits] == 0 {
                bits -= 1;
            }
            count[bits] -= 1;
            count[bits + 1] += 2;
            count[longest] -= 1;
            over -= 2;
        }
        let mut h = NODES;
        for bits in (1..=longest).rev() {
            let mut n = count[bits];
            while n != 0 {
                h -= 1;
                let m = usize::from(heap[h]);
                if m < N {
                    level[m] = bits as u8;
                    n -= 1;
                }
            }
        }
    }
    let mut lengths = [0; N];
    lengths[..=last].copy_from_slice(&level[..=last]);
    (lengths, last)
}

/// Codes for a block, and how they are written down in front of it.
pub struct OwnCodes {
    pub literals: Codes<286>,
    pub distances: Codes<30>,
    last: (usize, usize),
}
impl OwnCodes {
    /// As zlib chooses them for symbols that occur so often.
    pub fn of(literals: &[u32; 286], distances: &[u32; 30]) -> Self {
        let (a, last_a) = lengths_for(literals, 15);
        let (b, last_b) = lengths_for(distances, 15);
        Self { literals: Codes::new(a), distances: Codes::new(b), last: (last_a, last_b) }
    }
    /// `send_all_trees`
    pub fn write(&self, to: &mut BitWriter) {
        /// Calls f(symbol, further bits, how many of them) for lengths where some repeat.
        fn runs(lengths: &[u8], mut f: impl FnMut(usize, u32, u32)) {
            let (mut before, mut count, mut next) = (None, 0u32, Some(lengths[0]));
            let limits = |next: Option<u8>, now: Option<u8>| match next {
                Some(0) => (138, 3),
                _ if now.is_some() && next == now => (6, 3),
                _ => (7, 4),
            };
            let (mut most, mut least) = limits(next, None);
            for n in 0..lengths.len() {
                let now = next.unwrap();
                next = lengths.get(n + 1).copied();
                count += 1;
                if count < most && Some(now) == next {
                    continue;
                }
                if count < least {
                    (0..count).for_each(|_| f(now.into(), 0, 0));
                } else if now != 0 {
                    if before != Some(now) {
                        f(now.into(), 0, 0);
                        count -= 1;
                    }
                    f(16, count - 3, 2);
                } else if count <= 10 {
                    f(17, count - 3, 3);
                } else {
                    f(18, count - 11, 7);
                }
                (count, before) = (0, Some(now));
                (most, least) = limits(next, Some(now));
            }
        }
        let both = [&self.literals.lengths[..=self.last.0], &self.distances.lengths[..=self.last.1]];
        let mut often = [0u32; 19];
        both.iter().for_each(|x| runs(x, |s, _, _| often[s] += 1));
        let codes = Codes::new(lengths_for(&often, 7).0);
        let last = (3..19).rev().find(|&i| codes.lengths[ORDER[i]] != 0).unwrap_or(3);
        to.put(self.last.0 as u32 + 1 - 257, 5);
        to.put(self.last.1 as u32, 5);
        to.put(last as u32 + 1 - 4, 4);
        ORDER[..=last].iter().for_each(|&i| to.put(codes.lengths[i].into(), 3));
        for x in both {
            runs(x, |s, more, bits| {
                codes.put(s, to);
                to.put(more, bits);
            });
        }
    }
}
/// Those of the blocks that have no codes of their own.
pub fn usual_codes() -> (Codes<288>, Codes<30>) {
    let length = |i| match i {
        0..144 => 8,
        144..256 => 9,
        256..280 => 7,
        _ => 8,
    };
    (Codes::new(core::array::from_fn(length)), Codes::new([5; 30]))
}

/// How often symbols occur in a block.
#[derive(Clone)]
pub struct Often {
    /// And lengths.
    pub literals: [u32; 286],
    pub distances: [u32; 30],
}
impl Default for Often {
    fn default() -> Self {
        let mut literals = [0; 286];
        literals[256] = 1; // the end
        Self { literals, distances: [0; 30] }
    }
}
impl Often {
    #[inline(always)]
    pub fn count(&mut self, token: Token, byte: u8) {
        if token.is_match() {
            self.literals[length_symbol(token.length).0] += 1;
            self.distances[distance_symbol(token.distance).0] += 1;
        } else {
            self.literals[usize::from(byte)] += 1;
        }
    }
    pub fn codes(&self) -> OwnCodes {
        OwnCodes::of(&self.literals, &self.distances)
    }
}
/// Symbol, further bits and how many of them.
#[inline(always)]
pub fn length_symbol(length: u16) -> (usize, u32, u32) {
    let x = u32::from(length) - 3;
    match x {
        255 => (285, 0, 0),
        0..8 => (257 + x as usize, 0, 0),
        _ => {
            let bits = 29 - x.leading_zeros();
            ((257 + 4 * (bits + 1) + (x >> bits & 3)) as usize, x & ((1 << bits) - 1), bits)
        }
    }
}
#[inline(always)]
pub fn distance_symbol(distance: u16) -> (usize, u32, u32) {
    let x = u32::from(distance).wrapping_sub(1) & 0x7fff;
    if x < 4 {
        return (x as usize, 0, 0);
    }
    let bits = 30 - x.leading_zeros();
    ((2 * (bits + 1) + (x >> bits & 1)) as usize, x & ((1 << bits) - 1), bits)
}

#[cfg(test)]
mod tests {
    use super::*;

    /// zlib 1.3 for the same numbers.
    #[test]
    fn codes_of_zlib() {
        let mut often = [0u32; 19];
        assert_eq!(lengths_for(&often, 7).0[..3], [1, 1, 0]);
        often[5] = 3;
        let (lengths, last) = lengths_for(&often, 7);
        assert_eq!((lengths[0], lengths[5], last), (1, 1, 5));
        // Fibonacci numbers make codes as long as possible
        let mut f = [0u32; 30];
        (f[0], f[1]) = (1, 1);
        (2..30).for_each(|i| f[i] = f[i - 1] + f[i - 2]);
        let (lengths, last) = lengths_for(&f, 15);
        let space: u32 = lengths.iter().map(|l| 1u32 << (15 - l)).sum();
        assert_eq!((space, last, lengths[29]), (1 << 15, 29, 1));
        assert!(lengths.iter().all(|l| (1..=15).contains(l)));
    }
}
