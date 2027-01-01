/* SPDX-License-Identifier: Apache-2.0 */
/* SPDX-FileCopyrightText: Copyright (c) 2026 Revyr Labs */
#ifndef FERQON_CAPTURE_H
#define FERQON_CAPTURE_H

/* Service the active capture stream. Called once per main loop after inbound
 * serial commands are drained so capture never blocks command processing. */
void ferqon_capture_service(void);

#endif /* FERQON_CAPTURE_H */
