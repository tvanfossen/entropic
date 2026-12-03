// SPDX-License-Identifier: Apache-2.0
/**
 * @file download_verdict.h
 * @brief Is a model file already whole? (gh#184)
 *
 * `entropic download` decided a model was present when the path existed and
 * was non-empty. An interrupted transfer (a timeout at 9.0 of 10.0 GB, a
 * TLS record error, a full disk) was then reported as installed, and the
 * "rerun to resume" hint never resumed, because the rerun skipped the file.
 * The verdict here compares the file against the server's content-length
 * when it can be read, and against the registry's size otherwise.
 *
 * @version 2.14.7
 */

#pragma once

#include <cstdint>

namespace entropic::cli {

/// @brief What to do with a file at the model's target path.
enum class DownloadVerdict {
    fetch,      ///< Nothing there: download it
    resume,     ///< Shorter than expected: resume the transfer
    complete,   ///< Whole: nothing to do
    oversize,   ///< Larger than the server's file: refuse, tell the user
};

/**
 * @brief Decide whether a model file is whole (gh#184).
 *
 * The server's content-length is exact and wins when known. Without it
 * (offline, or a HEAD the CDN refuses), the registry's size_gb is rounded
 * to a tenth, so a file within 5% of it is taken as whole; a short one is
 * resumed. Either way a resume is cheap (curl --continue-at -), and taking
 * a partial file as installed is not.
 *
 * @param actual_bytes Size on disk (0 when absent).
 * @param remote_bytes Server's content-length, or 0 when unknown.
 * @param size_gb Registry size in GB (10^9 bytes), or 0 when unknown.
 * @return The verdict.
 * @utility
 * @version 2.14.7
 */
inline DownloadVerdict download_verdict(std::uint64_t actual_bytes,
                                        std::uint64_t remote_bytes,
                                        double size_gb) {
    DownloadVerdict v = DownloadVerdict::complete;
    if (actual_bytes == 0) {
        v = DownloadVerdict::fetch;
    } else if (remote_bytes > 0) {
        v = actual_bytes < remote_bytes ? DownloadVerdict::resume
          : actual_bytes > remote_bytes ? DownloadVerdict::oversize
          : DownloadVerdict::complete;
    } else if (size_gb > 0
               && static_cast<double>(actual_bytes) < size_gb * 0.95e9) {
        v = DownloadVerdict::resume;
    }
    return v;
}

}  // namespace entropic::cli
