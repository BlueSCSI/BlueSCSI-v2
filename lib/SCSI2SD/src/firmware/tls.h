/*
 * Copyright (c) 2023 joshua stein <jcs@jcs.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

#ifndef __NETWORK_TLS_H__
#define __NETWORK_TLS_H__ 1

#ifdef BLUESCSI_TLS

#include <bearssl.h>
#include <sys/types.h>

#ifdef __cplusplus
extern "C" {
#endif

#define SCSI_TLS_CMD				0x1d
#define SCSI_TLS_CMD_INIT			0x01
#define SCSI_TLS_CMD_STATUS			0x02
#define SCSI_TLS_CMD_READ_PLAIN		0x03
#define SCSI_TLS_CMD_WRITE_PLAIN	0x04
#define SCSI_TLS_CMD_READ_CIPHER	0x05
#define SCSI_TLS_CMD_WRITE_CIPHER	0x06
#define SCSI_TLS_CMD_CLOSE			0x07

/*
 * SCSI_TLS_CMD_STATUS response:
 *   0-1  engine state bits (BR_SSL_*)
 *   2-3  bytes of ciphertext the engine can accept
 *   4-5  bytes of plaintext the engine can accept
 *   6-7  BearSSL error code when BR_SSL_CLOSED is set
 *   8-   error message (when the CDB allocation length > 8)
 */
#define TLS_STATUS_HEADER_LEN		8
#define TLS_STATUS_MESSAGE_LEN		128

struct __attribute__((packed)) tls_init_request {
	uint8_t flags[2];
#define TLS_INIT_REQUEST_FLAG_NO_VERIFY		(1 << 0)
	uint8_t unix_time[4];
	char hostname[256];
};

struct br_x509_dates_context {
	const br_x509_class *vtable;
	br_x509_minimal_context *xc;
	br_x509_decoder_context dc;
	bool bad_found;
	uint32_t bad_notbefore_days, bad_notbefore_seconds;
	uint32_t bad_notafter_days, bad_notafter_seconds;
};

struct tls_context_entry {
	uint16_t id;
	br_sslio_context ioc;
	br_ssl_client_context sc;
	br_x509_minimal_context xc;
	struct br_x509_dates_context dates;
	unsigned char iobuf[BR_SSL_BUFSIZE_MONO];
};
#define TLS_CONTEXT_COUNT 1
extern struct tls_context_entry tls_contexts[TLS_CONTEXT_COUNT];

// root certificates loaded from the SD card by tlsLoadTrustAnchors()
extern const br_x509_trust_anchor *tls_trust_anchors;
extern size_t tls_trust_anchors_count;

void tlsLoadTrustAnchors(void);
void scsiTLSInit(void);
int scsiTLSCommand(void);

#ifdef __cplusplus
}
#endif

#endif // BLUESCSI_TLS

#endif
