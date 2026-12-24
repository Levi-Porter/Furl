//! Made-up contents of all kinds.
use crate::Rng;

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Kind {
    Zeros,
    Random,
    Text,
    Code,
    Table,
    Program,
    Repeats,
    Sound,
    Dense,
    Wide,
    Foreign,
    Mixed,
}
impl Kind {
    pub const ALL: [Kind; 12] = {
        use Kind::*;
        [Zeros, Random, Text, Code, Table, Program, Repeats, Sound, Dense, Wide, Foreign, Mixed]
    };
}

pub struct Content {
    pub rng: Rng,
    words: Vec<String>,
    program: Vec<u8>,
}
impl Content {
    pub fn new(name: &str) -> Self {
        let mut rng = Rng::new(name);
        let letter = |rng: &mut Rng| (b'a' + rng.below(26).min(rng.below(26)) as u8) as char;
        let words = (0..700).map(|_| (0..2 + rng.below(9)).map(|_| letter(&mut rng)).collect()).collect();
        let program = std::fs::read(std::env::current_exe().unwrap()).unwrap();
        Self { rng, words, program }
    }
    /// Some words come much more often than others.
    fn word(&mut self) -> &str {
        let most = 1 + self.rng.below(self.words.len());
        &self.words[self.rng.below(most)]
    }
    pub fn any(&mut self, n: usize) -> Vec<u8> {
        let kind = *self.rng.pick(&Kind::ALL);
        self.make(kind, n)
    }
    pub fn make(&mut self, kind: Kind, n: usize) -> Vec<u8> {
        let mut b = Vec::with_capacity(n + 64);
        match kind {
            Kind::Zeros => b.resize(n, 0),
            Kind::Random => {
                while b.len() < n {
                    b.extend_from_slice(&self.rng.number().to_le_bytes());
                }
            }
            Kind::Text => {
                while b.len() < n {
                    let at = b.len();
                    b.extend_from_slice(self.word().as_bytes());
                    if self.rng.one_in(9) {
                        b[at].make_ascii_uppercase();
                    }
                    let end = if self.rng.one_in(11) {
                        ". "
                    } else if self.rng.one_in(14) {
                        "\r\n"
                    } else {
                        " "
                    };
                    b.extend_from_slice(end.as_bytes());
                }
            }
            Kind::Code => {
                while b.len() < n {
                    let (r, w) = (&mut self.rng, &self.words);
                    let (a, c, number, d) = (r.below(40), r.below(9), r.below(100), r.below(30));
                    let line = format!("    if ({}_{} == {number}) return {};\n", w[a], w[c], w[d]);
                    b.extend_from_slice(line.as_bytes());
                }
            }
            Kind::Table => {
                for i in 0.. {
                    if b.len() >= n {
                        break;
                    }
                    let row = [i, 1000 + i * 7 + self.rng.below(5) as u32, self.rng.below(300) as u32, 0x3f80_0000];
                    row.iter().for_each(|x| b.extend_from_slice(&x.to_le_bytes()));
                }
            }
            Kind::Program => {
                let size = self.program.len();
                let at = if size > n { self.rng.below(size - n) } else { 0 };
                b.extend_from_slice(&self.program[at..size.min(at + n)]);
                while b.len() < n {
                    b.push(*self.rng.pick(&self.program));
                }
            }
            Kind::Repeats => {
                let size = 700 + self.rng.below(3000);
                let part = self.make(Kind::Random, size);
                while b.len() < n {
                    b.extend_from_slice(&part);
                    if self.rng.one_in(4) {
                        b.extend_from_slice(self.rng.pick(&self.words).as_bytes());
                    }
                }
            }
            // two channels of 16 bits
            Kind::Sound => {
                for i in 0u32.. {
                    if b.len() >= n {
                        break;
                    }
                    for pitch in [97, 131] {
                        let at = i.wrapping_mul(pitch) % 32768;
                        let wave = if at < 16384 { at } else { 32768 - at };
                        let v = (wave / 2) as i32 - 4096 + self.rng.below(32) as i32;
                        b.extend_from_slice(&(v as i16).to_le_bytes());
                    }
                }
            }
            // like the pictures of a camera: not random, but next to nothing can be saved
            Kind::Dense => {
                while b.len() < n {
                    let r = self.rng.number();
                    b.push(if r % 10 != 0 { (r >> 8) as u8 } else { (r >> 8) as u8 & 0xf0 });
                }
            }
            // UTF-16 with its mark, and now and then a letter of another kind
            Kind::Wide => {
                b.extend_from_slice(b"\xff\xfe");
                while b.len() < n {
                    let word = self.word().to_string() + " ";
                    for c in word.encode_utf16() {
                        let c = if self.rng.one_in(99) { self.rng.number() as u16 } else { c };
                        b.extend_from_slice(&c.to_le_bytes());
                    }
                }
            }
            // UTF-8 with two bytes to a letter
            Kind::Foreign => {
                while b.len() < n {
                    let word: String =
                        self.word().bytes().map(|c| char::from_u32(0x430 + u32::from(c - b'a')).unwrap()).collect();
                    b.extend_from_slice(word.as_bytes());
                    b.extend_from_slice(if self.rng.one_in(11) { b".\n" } else { b" " });
                }
            }
            Kind::Mixed => {
                while b.len() < n {
                    let kind = Kind::ALL[self.rng.below(Kind::ALL.len() - 1)];
                    let size = 1 + self.rng.below(n / 3 + 1);
                    b.extend_from_slice(&self.make(kind, size));
                }
            }
        }
        b.truncate(n);
        b
    }
}
