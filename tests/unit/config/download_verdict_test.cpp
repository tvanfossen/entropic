// SPDX-License-Identifier: Apache-2.0
/**
 * @file download_verdict_test.cpp
 * @brief A truncated model file is never taken as installed (gh#184).
 *
 * The figures are the ones measured in the issue: gemma4_a4b_iq2 cut at
 * 9,016,799,232 of 10,014,755,296 bytes, and mtp_e2b (97,817,664 bytes)
 * truncated to 10 MiB. Both were reported "already at ... nothing to do".
 *
 * @version 2.14.7
 */

#include <catch2/catch_test_macros.hpp>

#include "download_verdict.h"

using entropic::cli::DownloadVerdict;
using entropic::cli::download_verdict;

SCENARIO("v2.14.7: a truncated model file is resumed, not reported installed",
         "[cli][download][2.14.7][REQ-PROD-001]") {
    WHEN("the server's size is known") {
        CHECK(download_verdict(9016799232ULL, 10014755296ULL, 10.0)
              == DownloadVerdict::resume);
        CHECK(download_verdict(10485760ULL, 97817664ULL, 0.1)
              == DownloadVerdict::resume);
        CHECK(download_verdict(10014755296ULL, 10014755296ULL, 10.0)
              == DownloadVerdict::complete);
        CHECK(download_verdict(10014755297ULL, 10014755296ULL, 10.0)
              == DownloadVerdict::oversize);
    }
    WHEN("only the registry size is known (offline)") {
        CHECK(download_verdict(9016799232ULL, 0, 10.0)
              == DownloadVerdict::resume);
        CHECK(download_verdict(9800000000ULL, 0, 10.0)
              == DownloadVerdict::complete);
    }
    WHEN("nothing is on disk") {
        CHECK(download_verdict(0, 10014755296ULL, 10.0)
              == DownloadVerdict::fetch);
    }
}
