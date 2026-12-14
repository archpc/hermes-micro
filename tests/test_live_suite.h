#ifndef HM_TEST_LIVE_SUITE_H
#define HM_TEST_LIVE_SUITE_H

#include "test_suite.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Append live-HAL credential handling checks to `out`. Writes only inside
 * `tmp_dir` with a session-unique prefix and removes its files.
 */
void hm_run_live_suite(const char *tmp_dir, hm_test_report_t *out);

#ifdef __cplusplus
}
#endif

#endif /* HM_TEST_LIVE_SUITE_H */
