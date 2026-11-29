/* SPDX-License-Identifier: GPL-3.0-only */
#ifndef AZ_HARNESS_SANITIZER_PROBE_H
#define AZ_HARNESS_SANITIZER_PROBE_H

/* Retain one memory access and signed addition in a test-only artifact, even
 * when the real sources contain no operation eligible for a sanitizer hook. */
__attribute__((used)) static int az_sanitizer_probe(const volatile unsigned char *byte, int addend)
{
    return *byte + addend;
}

#endif
