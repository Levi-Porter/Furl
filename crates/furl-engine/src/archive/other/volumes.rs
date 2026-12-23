//! A file, or several ones that have been cut from one and are called a.001, a.002 and so on.
use std::path::{Path, PathBuf};

use crate::archive::io::File;
use crate::{Errc, Result};

pub struct Volumes {
    files: Vec<File>,
    ends: Vec<u64>,
}
fn is_first(path: &Path) -> bool {
    path.extension().is_some_and(|e| e == "001")
}
impl Volumes {
    /// All of them that lie next to the first one.
    pub fn open(path: &Path) -> Result<Self> {
        let mut v = Self::single(path)?;
        let mut n = 2;
        while is_first(path) && n < 1000 {
            match File::open(&path.with_extension(format!("{n:03}"))) {
                Err(e) if e.code == Errc::NotFound => break,
                file => v.add(file?)?,
            }
            n += 1;
        }
        Ok(v)
    }
    /// Just this file.
    pub fn single(path: &Path) -> Result<Self> {
        let mut v = Self { files: Vec::new(), ends: Vec::new() };
        v.add(File::open(path)?)?;
        Ok(v)
    }
    fn add(&mut self, file: File) -> Result {
        self.ends.push(self.size() + file.size()?);
        self.files.push(file);
        Ok(())
    }
    pub fn size(&self) -> u64 {
        self.ends.last().copied().unwrap_or(0)
    }
    /// Returns fewer bytes only at the end.
    pub fn read_at(&self, offset: u64, to: &mut [u8]) -> Result<usize> {
        let mut done = 0;
        for k in self.ends.partition_point(|&end| end <= offset)..self.files.len() {
            let at = offset + done as u64;
            let begin = if k != 0 { self.ends[k - 1] } else { 0 };
            let n = ((to.len() - done) as u64).min(self.ends[k] - at) as usize;
            let got = self.files[k].read_at(at - begin, &mut to[done..done + n])?;
            done += got;
            if got != n || done == to.len() {
                break;
            }
        }
        Ok(done)
    }
    /// What it was called before it was cut.
    pub fn name(path: &Path) -> PathBuf {
        if is_first(path) { path.with_extension("") } else { path.to_path_buf() }
    }
    /// Whether it is the first of several files that have been cut from one. What replaces it would not fit to the others.
    pub fn is_in_parts(path: &Path) -> bool {
        is_first(path)
    }
}
