//! For tests: blocks of sequences that no encoder would choose, coded in ways that no encoder would choose.
use super::lists::{BREAK, INSIDE, MAX_CONTEXTS, encode_list, list_space};
use super::{DISTANCES, GROUPS, LAST, LONG_REST, NEW, SECOND, SEGMENT, distance_class};
use crate::base::{Buffer, SLACK};

/// What a block stands for follows from the sequences, without any help from the decoder.
pub struct OddBlock {
    pub coded: Vec<u8>,
    pub content: Vec<u8>,
}

/// `random` gives a different number every time.
pub fn odd_block(n: usize, random: &mut dyn FnMut() -> u64) -> OddBlock {
    let mut below = |n: usize| if n == 0 { 0 } else { (random() % n as u64) as usize };
    let (mut coded, mut content) = (Vec::new(), Vec::<u8>::new());
    // any size up to `most`, small ones as likely as big ones
    let mut some_size = |most: usize| {
        let bits = 1 + below(24);
        below(most.min(1 << bits) + 1)
    };
    let (long_run, long_match) = (1 + some_size(300), 1 + some_size(n));
    let letters = 1 + below(256);
    let mut last = [1u32, 4, 8];
    let mut pairs = Buffer::<u16>::new();
    while content.len() < n {
        let end = n.min(content.len() + SEGMENT);
        let [mut tokens, mut literals, mut classes] = [const { Vec::<u8>::new() }; 3];
        let [mut more_literals, mut more_length, mut bits] = [const { Vec::<u8>::new() }; 3];
        let (mut places, mut bit) = (Vec::<u16>::new(), 0u32);
        while end - content.len() > 4 && below(500) != 0 {
            let room = end - content.len();
            let mut source = below(4) as u32;
            let run = below(long_run).min(room - 3);
            let at = content.len() + run;
            if at == 0 {
                break; // nothing to refer to
            }
            if source != NEW && last[source as usize - 1] as usize > at {
                source = NEW;
            }
            let distance = if source != NEW {
                last[source as usize - 1]
            } else {
                let most = if below(2) == 0 { at } else { at.min(40) };
                1 + below(most) as u32
            };
            let g = &GROUPS[source as usize];
            let shortest = usize::from(g.shortest);
            let length = (room - run).min(shortest + below(long_match));
            if length < shortest {
                break;
            }
            // short ones may also be written the long way
            let mut add_rest = |list: &mut Vec<u8>, rest: usize| {
                if rest < LONG_REST as usize && below(16) != 0 {
                    list.push(rest as u8);
                } else {
                    list.push(LONG_REST as u8);
                    list.extend_from_slice(&(rest as u32).to_le_bytes()[..3]);
                }
            };
            let (most_l, most_m) = (usize::from(g.literals) - 1, usize::from(g.lengths) - 1);
            let (l, m) = (run.min(most_l), (length - shortest).min(most_m));
            tokens.push((usize::from(g.first) + m * usize::from(g.literals) + l) as u8);
            if l == most_l {
                add_rest(&mut more_literals, run - l);
            }
            if m == most_m {
                add_rest(&mut more_length, length - shortest - m);
            }
            if source == NEW {
                let class = distance_class(distance);
                classes.push(class as u8);
                let d = DISTANCES[class as usize];
                for k in 0..d.bits {
                    if bit % 8 == 0 {
                        bits.push(0);
                    }
                    *bits.last_mut().unwrap() |= (((distance - d.base) >> 2 >> k & 1) << (bit % 8)) as u8;
                    bit += 1;
                }
            }
            last = match source {
                LAST => last,
                SECOND => [distance, last[0], last[2]],
                _ => [distance, last[0], last[1]],
            };
            add_literals(run, letters, &mut places, &mut literals, &mut content, &mut below);
            for _ in 0..length {
                content.push(content[content.len() - distance as usize]);
            }
        }
        add_literals(end - content.len(), letters, &mut places, &mut literals, &mut content, &mut below);
        places.resize(places.len() + SLACK, 0);
        if below(4) == 0 {
            bits.resize(bits.len() + below(20), 0); // more than anybody wants
        }
        for x in [&tokens, &literals, &classes, &more_literals, &more_length, &bits] {
            put_number(&mut coded, x.len());
        }
        let mut put = |list: &[u8], places: *const u16| {
            // as it is, or with up to eight codes
            let contexts = 1 + below(MAX_CONTEXTS);
            if below(3) == 0 {
                coded.push(0);
                coded.extend_from_slice(list);
                return;
            }
            let input = Buffer::copy_of(list);
            let mut out = Buffer::<u8>::with_size(list_space(list.len()));
            let size = unsafe { encode_list(input.ptr(), list.len(), places, contexts, out.mut_ptr(), &mut pairs) };
            coded.extend_from_slice(&out[..size]);
        };
        let none = core::ptr::null();
        put(&tokens, none);
        put(&more_literals, none);
        put(&more_length, none);
        put(&literals, places.as_ptr());
        put(&classes, none);
        coded.extend_from_slice(&bits);
    }
    OddBlock { coded, content }
}

fn add_literals(
    count: usize, letters: usize, places: &mut Vec<u16>, literals: &mut Vec<u8>, content: &mut Vec<u8>,
    below: &mut impl FnMut(usize) -> usize,
) {
    let from = literals.len();
    places.resize(from + count + 1, INSIDE);
    places[from] = BREAK;
    literals.extend((0..count).map(|_| below(letters) as u8));
    content.extend_from_slice(&literals[from..]);
}
fn put_number(to: &mut Vec<u8>, mut v: usize) {
    while v >= 128 {
        to.push(v as u8 | 128);
        v >>= 7;
    }
    to.push(v as u8);
}
