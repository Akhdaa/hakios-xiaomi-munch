/*
 * SPDX-License-Identifier: MIT
 * Adapted from JopangJovan/hackios-xnu-kernel-umi, umi_commcenter.h.
 * Firmware version source follows dekefake/hackios-op8pro's SDX55 notes.
 *
 * Copyright (c) 2025-2026 the HakiOS authors
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy
 * of this software and associated documentation files (the "Software"), to deal
 * in the Software without restriction, including without limitation the rights
 * to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
 * copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all
 * copies or substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
 * IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
 * FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
 * AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
 * LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
 * SOFTWARE.
 */
#ifndef _SYS_MUNCH_COMMCENTER_H_
#define _SYS_MUNCH_COMMCENTER_H_

#define MUNCH_MODEM_REVISION "kern.hakios.munch_modem_revision"
#define MUNCH_MODEM_REVISION_MAX 128
#define MUNCH_COMMCENTER_PDP "kern.hakios.munch_commcenter_pdp"
#define MUNCH_COMMCENTER_ONLINE "kern.hakios.munch_commcenter_online"

#include <stdbool.h>
#include <stdint.h>

/* Published together under the X55 TX lock. Zero means no live bearer. */
struct munch_commcenter_pdp {
	uint8_t subscription; /* 1-based WDS subscription */
	uint8_t family;
};

/* iOS 16.5 (20F66) ApplePDPHelper selector 11, in bits per second. */
struct munch_pdp_throughput {
	uint64_t output_max;
	uint64_t input_max;
	uint64_t output_effective;
	uint64_t input_effective;
};

#ifdef __cplusplus
extern "C" {
#endif

/* Called by the SDX55 mission worker after DMS comes online and before teardown. */
bool munch_commcenter_configured(void);
bool munch_commcenter_start(void);
void munch_commcenter_stop(void);

/* IOKit clients may update link metadata or hold the default IPv4 TX queue. */
int munch_commcenter_report_throughput(const struct munch_pdp_throughput *rates);
void munch_commcenter_hold_tx(bool hold);

#ifdef __cplusplus
}
#endif
#endif
