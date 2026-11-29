/* SPDX-License-Identifier: GPL-3.0-only */

/* A failed expectation must survive a callback that reports no scenarios. */
static int harness_scenarios(const char *id)
{
    (void)id;
    const char *mode = getenv("AZ_TEST_FUNCTIONAL_CONTROL");
    if (!mode) return 0;
    expect(strcmp(mode, "pass") == 0, "scenario assertion");
    return strcmp(mode, "fail-zero") != 0;
}
