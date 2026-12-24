//! Gets files from the web, over HTTPS only, with the network code, certificates and proxy settings of Windows.
use std::ffi::c_void;
use std::sync::Mutex;

use windows::Win32::Networking::WinHttp::*;
use windows::core::{Error, HSTRING, PCWSTR, Result, w};

#[derive(Clone, PartialEq, Eq, Debug, Default)]
pub struct Answer {
    /// Of HTTP. 0: there was no answer, see `error`.
    pub status: u32,
    pub body: Vec<u8>,
    /// One sentence for people.
    pub error: String,
}
impl Answer {
    fn failed(error: impl Into<String>) -> Self {
        Self { error: error.into(), ..Default::default() }
    }
    pub fn good(&self) -> bool {
        (200..300).contains(&self.status)
    }
    /// What to say when that is not what it should be.
    pub fn trouble(&self) -> Option<String> {
        if !self.error.is_empty() {
            return Some(self.error.clone());
        }
        (!self.good()).then(|| format!("GitHub does not answer (error {}).", self.status))
    }
}

pub trait Web: Send + Sync {
    /// Follows redirects. A good answer's body goes to `take` piece by piece, until that returns false; the answer then has an
    /// error. `Answer::body` stays empty.
    fn fetch(&self, url: &str, take: &mut dyn FnMut(&[u8]) -> bool) -> Answer;
    /// From another thread: ends the request that is under way at once, and every later one, until `resume()`.
    fn stop(&self);
    fn resume(&self);
}
/// The whole body, if it is not larger than `most`.
pub fn get(web: &dyn Web, url: &str, most: usize) -> Answer {
    let (mut body, mut too_much) = (Vec::new(), false);
    let mut answer = web.fetch(url, &mut |data| {
        too_much = data.len() > most - body.len();
        if !too_much {
            body.extend_from_slice(data);
        }
        !too_much
    });
    if too_much {
        answer.error = "The server sent something unexpected.".into();
    }
    answer.body = body;
    answer
}

struct Handle(*mut c_void);
impl Drop for Handle {
    fn drop(&mut self) {
        _ = unsafe { WinHttpCloseHandle(self.0) };
    }
}
// WinHTTP lets other threads close a handle.
unsafe impl Send for Handle {}

/// WinHTTP's own errors have no text in the system's tables.
fn describe(e: &Error) -> String {
    // the lower half of what Windows makes of an error of its own
    match e.code().0 as u32 & 0xffff {
        ERROR_WINHTTP_TIMEOUT => "The server did not answer in time.".into(),
        ERROR_WINHTTP_NAME_NOT_RESOLVED | ERROR_WINHTTP_CANNOT_CONNECT => {
            "GitHub cannot be reached. Check the internet connection.".into()
        }
        ERROR_WINHTTP_CONNECTION_ERROR => "The connection was interrupted.".into(),
        ERROR_WINHTTP_SECURE_FAILURE => "There is no secure connection to the server.".into(),
        code => format!("The network does not work (error {code})."),
    }
}
const STOPPED: &str = "The download was stopped.";
const NO_ADDRESS: &str = "That is no address for updates.";

/// The request that is under way. Closing its handle is the only way out of a call that waits for a server.
#[derive(Default)]
struct Request {
    handle: Option<Handle>,
    stopped: bool,
}
pub struct WindowsWeb {
    /// How the program introduces itself.
    name: String,
    request: Mutex<Request>,
}
impl WindowsWeb {
    pub fn new(name: impl Into<String>) -> Self {
        Self { name: name.into(), request: Mutex::default() }
    }
    fn request(&self) -> std::sync::MutexGuard<'_, Request> {
        self.request.lock().unwrap_or_else(|e| e.into_inner())
    }
    fn broken(&self, e: &Error) -> Answer {
        Answer::failed(if self.request().stopped { STOPPED.into() } else { describe(e) })
    }
    fn ask(&self, url: &[u16], take: &mut dyn FnMut(&[u8]) -> bool) -> Result<Answer> {
        // a length of 0 would mean "up to the next zero", wherever that may be
        if url.is_empty() {
            return Ok(Answer::failed(NO_ADDRESS));
        }
        unsafe {
            let mut parts = URL_COMPONENTS {
                dwStructSize: size_of::<URL_COMPONENTS>() as u32,
                dwHostNameLength: u32::MAX,
                dwUrlPathLength: u32::MAX,
                dwExtraInfoLength: u32::MAX,
                ..Default::default()
            };
            if WinHttpCrackUrl(url, 0, &mut parts).is_err() || parts.nScheme != WINHTTP_INTERNET_SCHEME_HTTPS {
                return Ok(Answer::failed(NO_ADDRESS));
            }
            let text = |at: *mut u16, length: u32| std::slice::from_raw_parts(at, length as usize);
            let host = HSTRING::from_wide(text(parts.lpszHostName.0, parts.dwHostNameLength));
            // what follows the path comes right behind it
            let path = text(parts.lpszUrlPath.0, parts.dwUrlPathLength + parts.dwExtraInfoLength);
            let path = HSTRING::from_wide(path);

            // the error is that of the last call, so it has to be asked for before a handle is closed
            let some = |h: *mut c_void| if h.is_null() { Err(Error::from_thread()) } else { Ok(Handle(h)) };
            let name = HSTRING::from(&self.name);
            let none = PCWSTR::null();
            let session = WinHttpOpen(&name, WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, none, none, 0);
            let session = some(session)?;
            _ = WinHttpSetTimeouts(session.0, 15_000, 15_000, 30_000, 30_000);
            let connection = some(WinHttpConnect(session.0, &host, parts.nPort, 0))?;
            // redirects are followed, but never from a secure address to one that is not
            let request =
                WinHttpOpenRequest(connection.0, w!("GET"), &path, none, none, std::ptr::null(), WINHTTP_FLAG_SECURE);
            let handle = some(request)?;
            {
                let mut now = self.request();
                if now.stopped {
                    return Ok(Answer::failed(STOPPED));
                }
                now.handle = Some(handle);
            }
            let result = Self::answer(request, take);
            let handle = self.request().handle.take();
            drop(handle);
            result
        }
    }
    unsafe fn answer(request: *mut c_void, take: &mut dyn FnMut(&[u8]) -> bool) -> Result<Answer> {
        unsafe {
            WinHttpSendRequest(request, None, None, 0, 0, 0)?;
            WinHttpReceiveResponse(request, std::ptr::null_mut())?;
            let (mut status, mut size) = (0u32, 4);
            let what = WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER;
            let to = Some((&raw mut status).cast());
            WinHttpQueryHeaders(request, what, PCWSTR::null(), to, &mut size, std::ptr::null_mut())?;
            let answer = Answer { status, ..Default::default() };
            if !answer.good() {
                return Ok(answer);
            }
            let mut buffer = vec![0u8; 128 << 10];
            loop {
                let mut n = 0;
                WinHttpReadData(request, buffer.as_mut_ptr().cast(), buffer.len() as u32, &mut n)?;
                if n == 0 {
                    return Ok(answer);
                }
                if !take(&buffer[..n as usize]) {
                    return Ok(Answer::failed(STOPPED));
                }
            }
        }
    }
}
impl Web for WindowsWeb {
    fn fetch(&self, url: &str, take: &mut dyn FnMut(&[u8]) -> bool) -> Answer {
        let url: Vec<u16> = url.encode_utf16().collect();
        self.ask(&url, take).unwrap_or_else(|e| self.broken(&e))
    }
    fn stop(&self) {
        let handle = {
            let mut request = self.request();
            request.stopped = true;
            request.handle.take()
        };
        drop(handle);
    }
    fn resume(&self) {
        self.request().stopped = false;
    }
}
