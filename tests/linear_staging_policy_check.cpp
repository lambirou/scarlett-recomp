// Host-only checks for the lifetime of packed linear refresh uploads.
// Build with /std:c++17 /EHsc /I src. The negative control must fail.
#include "startup_stubs/linear_buffer_backing.h"

#include <cstdio>
#include <cstring>

int main(int argc, char** argv)
{
    using x2w_startup::linear_detail::StagingUse;
    const bool lose_sibling = argc == 2 && std::strcmp(argv[1], "--lose-sibling") == 0;
    if (argc != 1 && !lose_sibling) return 2;
    bool passed = true;
    const auto expect = [&](bool result, const char* detail) {
        if (!result) std::fprintf(stderr, "%s\n", detail);
        passed &= result;
    };

    StagingUse upload;
    upload.reserve();
    expect(!upload.ready(10) && !upload.idle(10, 6000, 2000), "a reserved upload became reusable");
    upload.record_read();
    // The second work item packed into this upload fails to stage. It issues
    // no copy and must leave the first work item's GPU read intact.
    if (lose_sibling) upload.reserve();
    upload.finish(true, 11, 5000);
    expect(!upload.ready(10), "a failed sibling freed an upload still read by the GPU");
    expect(upload.ready(11), "a completed upload could not be reused");
    expect(!upload.ready(StagingUse::pending), "device removal certified a submitted upload");
    expect(!upload.idle(10, 7000, 2000) && !upload.idle(11, 4999, 2000) && !upload.idle(11, 6999, 2000) &&
               upload.idle(11, 7000, 2000),
           "trim disagreed with completion or the idle interval");

    upload.reserve();
    upload.record_read();
    upload.finish(true, 0, 7000);
    expect(!upload.ready(12) && !upload.idle(12, 10000, 2000), "failed Signal made a submitted upload reusable");

    StagingUse cancelled;
    cancelled.reserve();
    cancelled.record_read();
    cancelled.finish(false, 0, 7000);
    expect(cancelled.ready(11), "an unsubmitted recording pinned its staging upload");

    StagingUse failed;
    failed.reserve();
    failed.finish(true, 11, 7000);
    expect(failed.ready(10), "an upload with no emitted copy inherited another upload's fence");
    if (passed) std::puts("linear staging ownership checks passed");
    return passed ? 0 : 1;
}
