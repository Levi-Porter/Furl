// The library for archives of other kinds that Windows itself has had since 2018: libarchive, as
// archiveint.dll. It also serves Explorer and tar.exe. Nothing of it is linked: it is loaded when somebody
// needs it, always from the system folder.
#pragma once

#include "core/base.hpp"

namespace furl::archive::other {

struct archive;        // these are libarchive's
struct archive_entry;  // own types

// Its return values.
inline constexpr int kEnd = 1, kOk = 0, kRetry = -10, kWarn = -20, kFailed = -25, kFatal = -30;
// Kinds of entries.
inline constexpr u32 kKindMask = 0170000, kFile = 0100000, kFolder = 0040000, kLink = 0120000;

using ReadCallback = i64(archive*, void* self, const void** data);
using SeekCallback = i64(archive*, void* self, i64 offset, int whence);
using SkipCallback = i64(archive*, void* self, i64 size);
using WriteCallback = i64(archive*, void* self, const void* data, usize size);
using OpenCallback = int(archive*, void* self);

// Name, result, arguments.
#define FURL_LIBARCHIVE(F)                                                                      \
    F(archive_read_new, archive*, ())                                                           \
    F(archive_read_free, int, (archive*))                                                       \
    F(archive_read_support_filter_gzip, int, (archive*))                                        \
    F(archive_read_support_filter_bzip2, int, (archive*))                                       \
    F(archive_read_support_filter_compress, int, (archive*))                                    \
    F(archive_read_support_filter_lzma, int, (archive*))                                        \
    F(archive_read_support_filter_xz, int, (archive*))                                          \
    F(archive_read_support_filter_lzip, int, (archive*))                                        \
    F(archive_read_support_filter_zstd, int, (archive*))                                        \
    F(archive_read_support_filter_lz4, int, (archive*))                                         \
    F(archive_read_support_filter_rpm, int, (archive*))                                         \
    F(archive_read_support_format_ar, int, (archive*))                                          \
    F(archive_read_support_format_cab, int, (archive*))                                         \
    F(archive_read_support_format_cpio, int, (archive*))                                        \
    F(archive_read_support_format_empty, int, (archive*))                                       \
    F(archive_read_support_format_iso9660, int, (archive*))                                     \
    F(archive_read_support_format_lha, int, (archive*))                                         \
    F(archive_read_support_format_rar, int, (archive*))                                         \
    F(archive_read_support_format_rar5, int, (archive*))                                        \
    F(archive_read_support_format_raw, int, (archive*))                                         \
    F(archive_read_support_format_tar, int, (archive*))                                         \
    F(archive_read_support_format_warc, int, (archive*))                                        \
    F(archive_read_support_format_xar, int, (archive*))                                         \
    F(archive_read_support_format_zip, int, (archive*))                                         \
    F(archive_read_support_format_7zip, int, (archive*))                                        \
    F(archive_read_set_options, int, (archive*, const char*))                                   \
    F(archive_read_set_read_callback, int, (archive*, ReadCallback*))                           \
    F(archive_read_set_seek_callback, int, (archive*, SeekCallback*))                           \
    F(archive_read_set_skip_callback, int, (archive*, SkipCallback*))                           \
    F(archive_read_set_callback_data, int, (archive*, void*))                                   \
    F(archive_read_open1, int, (archive*))                                                      \
    F(archive_read_add_passphrase, int, (archive*, const char*))                                \
    F(archive_read_next_header, int, (archive*, archive_entry**))                               \
    F(archive_read_data_block, int, (archive*, const void**, usize*, i64*))                     \
    F(archive_read_header_position, i64, (archive*))                                            \
    F(archive_format, int, (archive*))                                                          \
    F(archive_format_name, const char*, (archive*))                                             \
    F(archive_filter_count, int, (archive*))                                                    \
    F(archive_filter_code, int, (archive*, int))                                                \
    F(archive_filter_bytes, i64, (archive*, int))                                               \
    F(archive_error_string, const char*, (archive*))                                            \
    F(archive_entry_pathname, const char*, (archive_entry*))                                    \
    F(archive_entry_pathname_w, const wchar_t*, (archive_entry*))                               \
    F(archive_entry_hardlink, const char*, (archive_entry*))                                    \
    F(archive_entry_hardlink_w, const wchar_t*, (archive_entry*))                               \
    F(archive_entry_filetype, u16, (archive_entry*))                                            \
    F(archive_entry_size, i64, (archive_entry*))                                                \
    F(archive_entry_size_is_set, int, (archive_entry*))                                         \
    F(archive_entry_mtime, i64, (archive_entry*))                                               \
    F(archive_entry_mtime_nsec, long, (archive_entry*))                                         \
    F(archive_entry_mtime_is_set, int, (archive_entry*))                                        \
    F(archive_entry_fflags, void, (archive_entry*, unsigned long*, unsigned long*))             \
    F(archive_entry_is_data_encrypted, int, (archive_entry*))                                   \
    F(archive_write_new, archive*, ())                                                          \
    F(archive_write_free, int, (archive*))                                                      \
    F(archive_write_set_format_zip, int, (archive*))                                            \
    F(archive_write_set_format_pax_restricted, int, (archive*))                                 \
    F(archive_write_set_format_raw, int, (archive*))                                            \
    F(archive_write_add_filter_gzip, int, (archive*))                                           \
    F(archive_write_add_filter_bzip2, int, (archive*))                                          \
    F(archive_write_add_filter_xz, int, (archive*))                                             \
    F(archive_write_add_filter_zstd, int, (archive*))                                           \
    F(archive_write_set_options, int, (archive*, const char*))                                  \
    F(archive_write_set_passphrase, int, (archive*, const char*))                               \
    F(archive_write_set_bytes_per_block, int, (archive*, int))                                  \
    F(archive_write_set_bytes_in_last_block, int, (archive*, int))                              \
    F(archive_write_open, int, (archive*, void*, OpenCallback*, WriteCallback*, OpenCallback*)) \
    F(archive_write_header, int, (archive*, archive_entry*))                                    \
    F(archive_write_data, i64, (archive*, const void*, usize))                                  \
    F(archive_write_finish_entry, int, (archive*))                                              \
    F(archive_write_close, int, (archive*))                                                     \
    F(archive_write_fail, int, (archive*))                                                      \
    F(archive_entry_new, archive_entry*, ())                                                    \
    F(archive_entry_free, void, (archive_entry*))                                               \
    F(archive_entry_copy_pathname_w, void, (archive_entry*, const wchar_t*))                    \
    F(archive_entry_set_size, void, (archive_entry*, i64))                                      \
    F(archive_entry_set_filetype, void, (archive_entry*, unsigned))                             \
    F(archive_entry_set_perm, void, (archive_entry*, u16))                                      \
    F(archive_entry_set_mtime, void, (archive_entry*, i64, long))                               \
    F(archive_entry_set_fflags, void, (archive_entry*, unsigned long, unsigned long))

struct Library {
#define FURL_DECLARE(name, result, arguments) result(__cdecl* name) arguments = nullptr;
    FURL_LIBARCHIVE(FURL_DECLARE)
#undef FURL_DECLARE

    // Throws an Error if this Windows does not have it, or one that is too old.
    [[nodiscard]] static const Library& get();
};

}  // namespace furl::archive::other
