//! What makes an update trustworthy: checksums and signatures, computed by Windows (CNG).
use std::ffi::c_void;

use windows::Win32::Foundation::{HLOCAL, LocalFree};
use windows::Win32::Security::Cryptography::*;

/// SHA-256 of data that comes piece by piece.
pub struct Sha256(BCRYPT_HASH_HANDLE);
// a handle that only one thread uses at a time
unsafe impl Send for Sha256 {}
impl Sha256 {
    pub fn new() -> Self {
        let mut hash = BCRYPT_HASH_HANDLE::default();
        let made = unsafe { BCryptCreateHash(BCRYPT_SHA256_ALG_HANDLE, &mut hash, None, None, 0) };
        Self(if made.is_ok() { hash } else { BCRYPT_HASH_HANDLE::default() })
    }
    pub fn add(&mut self, data: &[u8]) {
        for part in data.chunks(1 << 30) {
            if !self.0.is_invalid() && unsafe { BCryptHashData(self.0, part, 0) }.is_err() {
                self.end();
            }
        }
    }
    fn end(&mut self) {
        if !self.0.is_invalid() {
            _ = unsafe { BCryptDestroyHash(self.0) };
        }
        self.0 = BCRYPT_HASH_HANDLE::default();
    }
    /// None when Windows has not played along.
    fn digest(self) -> Option<[u8; 32]> {
        let mut digest = [0; 32];
        let ok = !self.0.is_invalid() && unsafe { BCryptFinishHash(self.0, &mut digest, 0) }.is_ok();
        ok.then_some(digest)
    }
    /// 64 hexadecimal digits in lower case, or nothing, which equals no checksum.
    pub fn finish(self) -> String {
        self.digest().map_or_else(String::new, |d| d.iter().map(|b| format!("{b:02x}")).collect())
    }
}
impl Drop for Sha256 {
    fn drop(&mut self) {
        self.end();
    }
}

struct Key(BCRYPT_KEY_HANDLE);
impl Drop for Key {
    fn drop(&mut self) {
        _ = unsafe { BCryptDestroyKey(self.0) };
    }
}
fn read_key(pem: &str) -> Option<Key> {
    let (pem, kind) = (pem.as_bytes(), CRYPT_STRING_BASE64HEADER);
    if pem.is_empty() {
        return None; // for Windows that would be text up to the next zero, wherever that may be
    }
    unsafe {
        let mut size = 0;
        CryptStringToBinaryA(pem, kind, None, &mut size, None, None).ok()?;
        let mut der = vec![0; size as usize];
        CryptStringToBinaryA(pem, kind, Some(der.as_mut_ptr()), &mut size, None, None).ok()?;
        der.truncate(size as usize);
        let (mut info, mut length) = (std::ptr::null_mut::<CERT_PUBLIC_KEY_INFO>(), 0);
        let to = Some((&raw mut info).cast::<c_void>());
        let (encoding, what) = (X509_ASN_ENCODING, X509_PUBLIC_KEY_INFO);
        CryptDecodeObjectEx(encoding, what, &der, CRYPT_DECODE_ALLOC_FLAG, None, to, &mut length).ok()?;
        let mut key = BCRYPT_KEY_HANDLE::default();
        let read = CryptImportPublicKeyInfoEx2(encoding, info, Default::default(), None, &mut key);
        LocalFree(Some(HLOCAL(info.cast())));
        read.ok().map(|()| Key(key))
    }
}

/// Whether `signature` is one of the owner of the key: RSA, PKCS #1 v1.5, over the SHA-256 of `data`. `public_key` is a PEM
/// text ("-----BEGIN PUBLIC KEY-----").
pub fn is_signed(data: &[u8], signature: &[u8], public_key: &str) -> bool {
    let mut sha = Sha256::new();
    sha.add(data);
    let (Some(digest), Some(key)) = (sha.digest(), read_key(public_key)) else { return false };
    let padding = BCRYPT_PKCS1_PADDING_INFO { pszAlgId: BCRYPT_SHA256_ALGORITHM };
    let padding = Some((&raw const padding).cast::<c_void>());
    !signature.is_empty()
        && unsafe { BCryptVerifySignature(key.0, padding, &digest, signature, BCRYPT_PAD_PKCS1) }.is_ok()
}

#[cfg(test)]
mod tests {
    use super::*;

    fn sha(pieces: &[&[u8]]) -> String {
        let mut sha = Sha256::new();
        pieces.iter().for_each(|p| sha.add(p));
        sha.finish()
    }
    #[test]
    fn checksums() {
        let abc = "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
        assert_eq!(sha(&[]), "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
        assert_eq!((sha(&[b"abc"]).as_str(), sha(&[b"a", b"", b"bc"]).as_str()), (abc, abc));
    }
    #[test]
    fn rubbish_is_not_signed() {
        for key in ["", "x", crate::update::key::RELEASE_KEY] {
            for signature in [&b""[..], b"x", &[1; 384]] {
                assert!(!is_signed(b"data", signature, key));
            }
        }
        assert!(read_key(crate::update::key::RELEASE_KEY).is_some());
    }
}
