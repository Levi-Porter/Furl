//! Order-preserving prefix codes for characters given the one before.
//!
//! A code string compares like the text that it stands for, but 64 bits of it cover 10 to 20 characters rather than 8,
//! so that far fewer suffixes agree in their first word.
use crate::base::load;

#[repr(C, align(64))]
pub struct Codes {
    pub pair: [u32; 65536], // code of a character given the one before, [before | character << 8]
    pub first: [u32; 256],  // code of the first character of a key
}

/// A code of 1 to 26 bits is stored with its length in the top six bits and the code itself left-aligned below. The
/// table has to share the L2 cache with a good deal else, so it should be small.
const BITS: u32 = 26;
fn make(bits: u32, length: u32) -> u32 {
    length << BITS | bits << (BITS - length)
}
#[inline(always)]
pub fn length(code: u32) -> u32 {
    code >> BITS
}
/// Puts a code in front of a code string.
#[inline(always)]
pub fn prepend(code: u32, string: u64) -> u64 {
    string >> (code >> BITS) | u64::from(code) << (64 - BITS)
}

/// Evenly spaced stretches of a text.
pub struct Sample {
    pub stretch: u32,
    pub count: u32,
    step: f64,
}
impl Sample {
    pub fn new(n: u32, bytes: u32) -> Self {
        let stretch = (n - 1).min(512);
        let count = (bytes.min(n - 1) / stretch).max(1);
        let step = if count > 1 { f64::from(n - 1 - stretch) / f64::from(count - 1) } else { 0.0 };
        Self { stretch, count, step }
    }
    pub fn at(&self, k: u32) -> u32 {
        (f64::from(k) * self.step) as u32
    }
}

impl Codes {
    /// Code string of the suffix at `p`, given the character before it, from that of the suffix one further right.
    #[inline(always)]
    pub unsafe fn extend(&self, p: *const u8, string: u64) -> u64 {
        prepend(*self.pair.as_ptr().add(usize::from(load::<u16>(p.sub(1)))), string)
    }
    /// A key is the code string of a suffix by itself.
    #[inline(always)]
    pub fn key(&self, character: u8, string: u64) -> u64 {
        prepend(self.first[usize::from(character)], string)
    }
    pub fn lowest_key(&self, a: u32) -> u64 {
        prepend(self.first[a as usize & 255], 0)
    }
    /// Smallest and largest key of a suffix that starts with these two characters.
    pub fn lowest_key_of(&self, a: u32, b: u32) -> u64 {
        prepend(self.first[a as usize & 255], prepend(self.pair[(a | b << 8) as usize & 0xffff], 0))
    }
    pub fn highest_key_of(&self, a: u32, b: u32) -> u64 {
        prepend(self.first[a as usize & 255], prepend(self.pair[(a | b << 8) as usize & 0xffff], u64::MAX))
    }
    /// The first two characters of a suffix with this key, the first one in the high byte.
    pub fn first_two(&self, key: u64) -> u32 {
        let (mut a, mut b) = (0, 0);
        for step in [128, 64, 32, 16, 8, 4, 2, 1] {
            a += if key >= self.lowest_key(a + step) { step } else { 0 };
        }
        for step in [128, 64, 32, 16, 8, 4, 2, 1] {
            b += if key >= self.lowest_key_of(a, b + step) { step } else { 0 };
        }
        a << 8 | b
    }

    /// Finds good codes from a sample of the text, n >= 2. Returns their average length.
    pub unsafe fn build(&mut self, text: *const u8, n: u32, pairs: &mut [[u32; 256]; 256]) -> f64 {
        for row in pairs.iter_mut() {
            row.fill(0); // [before][character]
        }
        let from = Sample::new(n, (n / 16).max(65536));
        for k in 0..from.count {
            let p = text.add(from.at(k) as usize);
            for i in 0..from.stretch as usize {
                pairs[usize::from(*p.add(i))][usize::from(*p.add(i + 1))] += 1;
            }
        }
        let mut single = [0u32; 256];
        for row in pairs.iter() {
            for (sum, c) in single.iter_mut().zip(row) {
                *sum += c;
            }
        }
        let mut weight = [0u32; 258];
        let mut below = [0u32; 257]; // share of characters smaller than c, in 1/1024
        let mut total = 0u32;
        for c in 0..256 {
            weight[c + 1] = weight[c] + single[c] * 16 + 1;
            total += single[c];
        }
        let mut sum = 0;
        for c in 0..256 {
            sum += single[c];
            below[c + 1] = (u64::from(sum) * 1024 / u64::from(total)) as u32;
        }
        split(&weight, 256, 10, |c, bits, length| self.first[c as usize] = make(bits, length));

        let unit = if total > 2_000_000 { 64 } else { 1024 };
        let mut code_length = 0u64;
        for (before, row) in pairs.iter().enumerate() {
            let seen = row.iter().filter(|n| **n != 0).count() as u32;
            let sum: u32 = row.iter().sum();
            if sum < 32 {
                for c in 0..256 {
                    self.pair[before | c << 8] = self.first[c];
                }
            } else {
                // One leaf per character seen here and one for each gap between them. New characters are the more
                // likely the more different ones there are.
                let mut begin = [0u32; 258];
                let mut leaves = 0;
                let novel = seen * (unit / 64);
                let mut c = 0;
                while c < 256 {
                    begin[leaves] = c as u32;
                    let first = c;
                    let mut w = row[c] * unit;
                    c += 1;
                    if row[first] == 0 {
                        while c < 256 && row[c] == 0 {
                            c += 1;
                        }
                        w = 1;
                    }
                    weight[leaves + 1] = weight[leaves] + w + (novel * (below[c] - below[first]) >> 4);
                    leaves += 1;
                }
                begin[leaves] = 256;
                split(&weight, leaves as u32, 10, |leaf, bits, length| {
                    let c = begin[leaf as usize];
                    let k = begin[leaf as usize + 1] - c;
                    let extra = 32 - (k - 1).leading_zeros();
                    for i in 0..k {
                        self.pair[before | ((c + i) as usize) << 8] = make(bits << extra | i, length + extra);
                    }
                });
            }
            for (c, n) in row.iter().enumerate() {
                code_length += u64::from(n.wrapping_mul(length(self.pair[before | c << 8])));
            }
        }
        (code_length as f64 / f64::from(total)).max(1.0)
    }
}

/// Order-preserving prefix code for `leaves` >= 2 symbols with cumulated weights: split where the halves weigh about
/// the same. From depth `limit` on, split by number, which bounds the length.
fn split(weight: &[u32], leaves: u32, limit: u32, mut put: impl FnMut(u32, u32, u32)) {
    #[derive(Clone, Copy)]
    struct Range {
        bits: u32,
        low: u32,
        high: u32,
        length: u32,
    }
    let mut stack = [Range { bits: 0, low: 0, high: 0, length: 0 }; 48];
    let mut top = 0;
    let mut r = Range { bits: 0, low: 0, high: leaves, length: 0 };
    let w = |i: u32| weight[i as usize];
    loop {
        while r.high - r.low > 1 {
            let mut at;
            if r.length < limit {
                // First cut in (low, high) at or above the middle, or the one before if that is closer.
                let middle = w(r.low).wrapping_add(w(r.high)).wrapping_add(1) / 2;
                at = r.low + 1;
                let mut rest = r.high - 1 - at;
                while rest != 0 {
                    let half = rest.div_ceil(2);
                    let below = w(at + half - 1) < middle;
                    at += if below { half } else { 0 };
                    rest = if below { rest - half } else { half - 1 };
                }
                if at > r.low + 1 && middle.wrapping_sub(w(at - 1)) <= w(at).wrapping_sub(middle) {
                    at -= 1;
                }
            } else {
                at = (r.low + r.high) / 2;
            }
            stack[top] = Range { bits: r.bits << 1 | 1, low: at, high: r.high, length: r.length + 1 };
            top += 1;
            r = Range { bits: r.bits << 1, low: r.low, high: at, length: r.length + 1 };
        }
        put(r.low, r.bits, r.length);
        if top == 0 {
            return;
        }
        top -= 1;
        r = stack[top];
    }
}
