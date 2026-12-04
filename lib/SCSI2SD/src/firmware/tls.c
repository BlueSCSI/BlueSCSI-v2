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

#include <stdio.h>
#include <string.h>

#include <pico/rand.h>

#include "scsi.h"
#include "scsi2sd_time.h"
#include "scsiPhy.h"
#include "config.h"

#ifdef BLUESCSI_TLS

#include "tls.h"

struct tls_context_entry tls_contexts[TLS_CONTEXT_COUNT] = { 0 };

// private x509 decoder state
struct br_x509_insecure_context {
	const br_x509_class *vtable;
	bool done_cert;
	const uint8_t *match_fingerprint;
	br_sha1_context sha1_cert;
	bool allow_self_signed;
	br_sha256_context sha256_subject;
	br_x509_decoder_context ctx;
} x509_insecure;

static struct {
	enum tls_engine_op {
		TLS_OP_CLIENT_RESET,
		TLS_OP_RECVREC_ACK,
		TLS_OP_RECVAPP_ACK,
		TLS_OP_SENDREC_ACK,
		TLS_OP_SENDAPP_ACK,
		TLS_OP_FLUSH,
		TLS_OP_CLOSE,
	} op;
	struct tls_context_entry *tce;
	size_t len;
	const char *hostname;
} tls_engine_call;

void br_x509_insecure_init(struct br_x509_insecure_context *ctx);
void br_x509_dates_init(struct br_x509_dates_context *ctx, br_x509_minimal_context *xc);
static void tls_engine(enum tls_engine_op op, struct tls_context_entry *tce, size_t len, const char *hostname);
static void tls_error_message(struct tls_context_entry *tce, int err, char *buf, size_t len);
static void tls_engine_call_core1(void);

void scsiTLSInit()
{
	LOGMSG_F("Initializing TLS", 0);

	memset(&tls_contexts, 0, sizeof(tls_contexts));
}

int scsiTLSCommand()
{
	int handled = 1;
	int parityError = 0;
	uint32_t size = scsiDev.cdb[4] + (scsiDev.cdb[3] << 8);
	uint8_t command = scsiDev.cdb[0];
	uint8_t tls_id;

	DBGMSG_F("------ in scsiTLSCommand with command 0x%02x (size %d)", command, size);

	switch (command) {
	case SCSI_TLS_CMD:
		tls_id = scsiDev.cdb[2];

		switch (scsiDev.cdb[1]) {
		case SCSI_TLS_CMD_INIT: {
			// create a new tls context
			struct tls_init_request req = { 0 };
			struct tls_context_entry *tce = NULL;

			scsiEnterPhase(DATA_OUT);
			parityError = 0;
			scsiRead((uint8_t *)&req, sizeof(req), &parityError);
			req.hostname[sizeof(req.hostname) - 1] = '\0';

			for (int i = 0; i < TLS_CONTEXT_COUNT; i++)
			{
				if (tls_contexts[i].id == tls_id || tls_contexts[i].id == 0) {
					memset(&tls_contexts[i], 0, sizeof(tls_contexts[i]));
					tls_contexts[i].id = tls_id;
					tce = &tls_contexts[i];
					break;
				}
			}

			if (tce == NULL)
			{
				LOGMSG_F("SCSI_TLS_CMD_INIT[%d] with no free slots, taking first", tls_id);
				memset(&tls_contexts[0], 0, sizeof(tls_contexts[0]));
				tls_contexts[0].id = tls_id;
				tce = &tls_contexts[0];
			}

			uint16_t flags = (req.flags[0] << 8) + req.flags[1];
			uint32_t now = (req.unix_time[0] << 24) + (req.unix_time[1] << 16) + (req.unix_time[2] << 8) + (req.unix_time[3]);
			LOGMSG_F("SCSI_TLS_CMD_INIT[%d] for \"%s\" with now %lu, flags %s", tls_id, req.hostname, now, (flags & TLS_INIT_REQUEST_FLAG_NO_VERIFY ? "INSECURE" : ""));

			br_ssl_client_init_full(&tce->sc, &tce->xc, tls_trust_anchors, tls_trust_anchors_count);

			if (flags & TLS_INIT_REQUEST_FLAG_NO_VERIFY) {
				br_x509_insecure_init(&x509_insecure);
				br_ssl_engine_set_x509(&tce->sc.eng, &x509_insecure.vtable);
			}
			else
			{
				br_x509_dates_init(&tce->dates, &tce->xc);
				br_ssl_engine_set_x509(&tce->sc.eng, &tce->dates.vtable);
			}

			br_ssl_engine_set_buffer(&tce->sc.eng, &tce->iobuf, sizeof(tce->iobuf), 0);
			br_ssl_engine_add_flags(&tce->sc.eng, BR_OPT_TOLERATE_NO_CLIENT_AUTH);

			uint32_t seed[8];
			for (size_t i = 0; i < sizeof(seed) / sizeof(seed[0]); i++)
			{
				seed[i] = get_rand_32();
			}
			br_ssl_engine_inject_entropy(&tce->sc.eng, seed, sizeof(seed));

			tls_engine(TLS_OP_CLIENT_RESET, tce, 0, req.hostname);

			uint32_t days = (now / 86400) + 719528;
			uint32_t sec = now % 86400;

			LOGMSG_F("xc days %d seconds %d", tce->xc.days, tce->xc.seconds);
			br_x509_minimal_set_time(&tce->xc, days, sec);
			LOGMSG_F("now xc days %d seconds %d", tce->xc.days, tce->xc.seconds);

			scsiDev.status = GOOD;
			scsiDev.phase = STATUS;
			break;
		}
		case SCSI_TLS_CMD_STATUS: {
			struct tls_context_entry *tce = NULL;
			unsigned int status;
			size_t avail;

			for (int i = 0; i < TLS_CONTEXT_COUNT; i++)
			{
				if (tls_contexts[i].id == tls_id)
				{
					tce = &tls_contexts[i];
					break;
				}
			}

			if (tce == NULL)
			{
				LOGMSG_F("SCSI_TLS_CMD_STATUS[%d] with no context?", tls_id);
				scsiDev.status = CHECK_CONDITION;
				scsiDev.phase = STATUS;
				break;
			}

			status = br_ssl_engine_current_state(&tce->sc.eng);

			scsiDev.dataLen = TLS_STATUS_HEADER_LEN;
			memset(scsiDev.data, 0, TLS_STATUS_HEADER_LEN + 1);

			// status bits
			scsiDev.data[0] = (status >> 8) & 0xff;
			scsiDev.data[1] = status & 0xff;

			if (status & BR_SSL_CLOSED)
			{
				int error = br_ssl_engine_last_error(&tce->sc.eng);
				char *msg = (char *)&scsiDev.data[TLS_STATUS_HEADER_LEN];

				scsiDev.data[6] = (error >> 8) & 0xff;
				scsiDev.data[7] = error & 0xff;

				tls_error_message(tce, error, msg, TLS_STATUS_MESSAGE_LEN);
				LOGMSG_F("SCSI_TLS_CMD_STATUS[%d] closed, error %d: %s", tls_id, error, msg);
			}
			else
			{
				// size of ciphertext the client can write
				if (status & BR_SSL_RECVREC) {
					br_ssl_engine_recvrec_buf(&tce->sc.eng, &avail);
					scsiDev.data[2] = (avail >> 8) & 0xff;
					scsiDev.data[3] = avail & 0xff;
				}

				// size of plaintext the client can write
				if (status & BR_SSL_SENDAPP) {
					br_ssl_engine_sendapp_buf(&tce->sc.eng, &avail);
					scsiDev.data[4] = (avail >> 8) & 0xff;
					scsiDev.data[5] = avail & 0xff;
				}

				scsiDev.data[6] = 0;
				scsiDev.data[7] = 0;
			}

			if (size > TLS_STATUS_HEADER_LEN)
			{
				size_t msglen = strlen((char *)&scsiDev.data[TLS_STATUS_HEADER_LEN]) + 1;

				if (TLS_STATUS_HEADER_LEN + msglen > size)
				{
					msglen = size - TLS_STATUS_HEADER_LEN;
					scsiDev.data[size - 1] = '\0';
				}
				scsiDev.dataLen = TLS_STATUS_HEADER_LEN + msglen;
			}

			LOGMSG_F("SCSI_TLS_CMD_STATUS[%d] status 0x%02x - %02x %02x %02x %02x %02x %02x %02x %02x (%d bytes)",
			  tls_id, status, scsiDev.data[0], scsiDev.data[1], scsiDev.data[2], scsiDev.data[3], scsiDev.data[4],
			  scsiDev.data[5], scsiDev.data[6], scsiDev.data[7], scsiDev.dataLen);

			scsiEnterPhase(DATA_IN);
			scsiWrite(scsiDev.data, scsiDev.dataLen);
			while (!scsiIsWriteFinished(NULL))
			{
				platform_poll();
			}
			scsiFinishWrite();

			scsiDev.status = GOOD;
			scsiDev.phase = STATUS;
			break;
		}
		case SCSI_TLS_CMD_READ_PLAIN:
		case SCSI_TLS_CMD_READ_CIPHER: {
			// read plaintext or ciphertext from a tls context
			struct tls_context_entry *tce = NULL;
			unsigned char *buf = NULL;
			int status;
			size_t avail = 0;

			for (int i = 0; i < TLS_CONTEXT_COUNT; i++)
			{
				if (tls_contexts[i].id == tls_id)
				{
					tce = &tls_contexts[i];
					break;
				}
			}

			if (tce == NULL)
			{
				LOGMSG_F("SCSI_TLS_CMD_READ[%d] no context?", tls_id);
				scsiDev.status = CHECK_CONDITION;
				scsiDev.phase = STATUS;
				break;
			}

			status = br_ssl_engine_current_state(&tce->sc.eng);

			if (status & BR_SSL_CLOSED)
			{
				LOGMSG_F("SCSI_TLS_CMD_READ[%d] closed, error %d", tls_id, br_ssl_engine_last_error(&tce->sc.eng));
			}
			else if (scsiDev.cdb[1] == SCSI_TLS_CMD_READ_PLAIN)
			{
				// "recvapp: obtain some application data (plaintext) from the engine."
				if (status & BR_SSL_RECVAPP)
				{
					buf = br_ssl_engine_recvapp_buf(&tce->sc.eng, &avail);
					LOGMSG_F("SCSI_TLS_CMD_READ_PLAIN[%d] %zu available", tls_id, avail);
				}
				else
				{
					LOGMSG_F("SCSI_TLS_CMD_READ_PLAIN[%d] nothing available", tls_id);
				}
			}
			else if (scsiDev.cdb[1] == SCSI_TLS_CMD_READ_CIPHER)
			{
				// "sendrec: get records from the engine, to be conveyed to the peer."
				if (status & BR_SSL_SENDREC)
				{
					buf = br_ssl_engine_sendrec_buf(&tce->sc.eng, &avail);
					LOGMSG_F("SCSI_TLS_CMD_READ_CIPHER[%d] %zu available", tls_id, avail);
				}
				else
				{
					LOGMSG_F("SCSI_TLS_CMD_READ_CIPHER[%d] nothing available", tls_id);
				}
			}
			else
			{
				scsiDev.status = CHECK_CONDITION;
				scsiDev.phase = STATUS;
				break;
			}

			if (avail > size)
			{
				LOGMSG_F("SCSI_TLS_CMD_READ[%d] clamping avail from %zu to user's buf size %zu", tls_id, avail, size);
				avail = size;
			}
				
			if (avail > sizeof(scsiDev.data) - 2)
			{
				LOGMSG_F("SCSI_TLS_CMD_READ[%d] clamping avail from %zu to our buf size %zu", tls_id, avail, sizeof(scsiDev.data) - 2);
				avail = sizeof(scsiDev.data) - 2;
			}

			scsiDev.dataLen = 2;
			scsiDev.data[0] = (avail >> 8) & 0xff;
			scsiDev.data[1] = avail & 0xff;

			// send length, then wait and then send data
			scsiEnterPhase(DATA_IN);
			scsiWrite(scsiDev.data, 2);
			while (!scsiIsWriteFinished(NULL))
			{
				platform_poll();
			}
			scsiFinishWrite();

			if (avail > 0) {
				// then pause
				s2s_delay_us(80);

				LOGMSG_F("sending data of length %zu: ", avail);
				//log_buf(buf, avail);

				// then send the actual data
				scsiWrite(buf, avail);
				while (!scsiIsWriteFinished(NULL))
				{
					platform_poll();
				}
				scsiFinishWrite();
			}

			scsiDev.status = GOOD;
			scsiDev.phase = STATUS;

			if (avail)
			{
				if (scsiDev.cdb[1] == SCSI_TLS_CMD_READ_PLAIN)
				{
					tls_engine(TLS_OP_RECVAPP_ACK, tce, avail, NULL);
				}
				else if (scsiDev.cdb[1] == SCSI_TLS_CMD_READ_CIPHER)
				{
					tls_engine(TLS_OP_SENDREC_ACK, tce, avail, NULL);
				}
			}

			break;
		}
		case SCSI_TLS_CMD_WRITE_PLAIN:
		case SCSI_TLS_CMD_WRITE_CIPHER: {
			// write plaintext or ciphertext to a tls context
			struct tls_context_entry *tce = NULL;
			unsigned char *buf, *dataoff;
			size_t avail, wsize;

			for (int i = 0; i < TLS_CONTEXT_COUNT; i++)
			{
				if (tls_contexts[i].id == tls_id)
				{
					tce = &tls_contexts[i];
					break;
				}
			}

			if (tce == NULL)
			{
				LOGMSG_F("SCSI_TLS_CMD_WRITE[%d] with no context?", tls_id);
				scsiDev.status = CHECK_CONDITION;
				scsiDev.phase = STATUS;
				break;
			}

			if (br_ssl_engine_current_state(&tce->sc.eng) & BR_SSL_CLOSED)
			{
				LOGMSG_F("SCSI_TLS_CMD_WRITE[%d] closed, error %d", tls_id, br_ssl_engine_last_error(&tce->sc.eng));
				scsiDev.status = CHECK_CONDITION;
				scsiDev.phase = STATUS;
				break;
			}

			if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_PLAIN)
			{
				// "sendapp: push some application data (plaintext) into the engine."
				buf = br_ssl_engine_sendapp_buf(&tce->sc.eng, &avail);
				if (buf == NULL || avail == 0)
				{
					LOGMSG_F("SCSI_TLS_CMD_WRITE_PLAIN[%d] no space available for %zu", tls_id, size);
					scsiDev.status = BUSY;
					scsiDev.phase = STATUS;
					break;
				}
				LOGMSG_F("SCSI_TLS_CMD_WRITE_PLAIN[%d] %zu available, need to write %zu", tls_id, avail, size);
			}
			else if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_CIPHER)
			{
				// "recvrec: inject records freshly obtained from the peer, into the engine."
				buf = br_ssl_engine_recvrec_buf(&tce->sc.eng, &avail);
				if (buf == NULL || avail == 0)
				{
					LOGMSG_F("SCSI_TLS_CMD_WRITE_CIPHER[%d] no space available for %zu", tls_id, size);
					scsiDev.status = BUSY;
					scsiDev.phase = STATUS;
					break;
				}
				LOGMSG_F("SCSI_TLS_CMD_WRITE_CIPHER[%d] %zu available, need to write %zu", tls_id, avail, size);
			}
			else
			{
				scsiDev.status = CHECK_CONDITION;
				scsiDev.phase = STATUS;
				break;
			}

			scsiEnterPhase(DATA_OUT);
			parityError = 0;
			scsiRead(scsiDev.data, size, &parityError);
			
			//LOGMSG_F("read data of length %zu: ", size);
			//log_buf(scsiDev.data, size);

			wsize = size;
			dataoff = scsiDev.data;

			while (wsize > 0)
			{
				if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_PLAIN)
				{
					buf = br_ssl_engine_sendapp_buf(&tce->sc.eng, &avail);
				}
				else if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_CIPHER)
				{
					buf = br_ssl_engine_recvrec_buf(&tce->sc.eng, &avail);
				}

				if (buf == NULL || avail == 0)
				{
					LOGMSG_F("XXX: accepted write data but have no buffer space available to send remaining %zu bytes of %zu", wsize, size);
					LOGMSG_F("ssl engine status 0x%x", br_ssl_engine_current_state(&tce->sc.eng));
					scsiDev.status = CHECK_CONDITION;
					scsiDev.phase = STATUS;
					break;
				}

				if (avail > wsize)
					avail = wsize;

				memcpy(buf, dataoff, avail);
				wsize -= avail;
				dataoff += avail;

				if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_PLAIN)
				{
					LOGMSG_F("SCSI_TLS_CMD_WRITE_PLAIN[%d] acked %zu bytes, %zu left", tls_id, avail, wsize);
					tls_engine(TLS_OP_SENDAPP_ACK, tce, avail, NULL);
				}
				else if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_CIPHER)
				{
					LOGMSG_F("SCSI_TLS_CMD_WRITE_CIPHER[%d] acked %zu bytes, %zu left", tls_id, avail, wsize);
					tls_engine(TLS_OP_RECVREC_ACK, tce, avail, NULL);
				}
			}

			if (scsiDev.cdb[1] == SCSI_TLS_CMD_WRITE_PLAIN)
			{
				LOGMSG_F("SCSI_TLS_CMD_WRITE_PLAIN[%d] flushing buffer", tls_id);
				tls_engine(TLS_OP_FLUSH, tce, 0, NULL);
			}
			break;
		}
		case SCSI_TLS_CMD_CLOSE: {
			// close a tls context
			bool found = false;

			for (int i = 0; i < TLS_CONTEXT_COUNT; i++)
			{
				if (tls_contexts[i].id == tls_id)
				{
					tls_engine(TLS_OP_CLOSE, &tls_contexts[i], 0, NULL);
					found = true;
					break;
				}
			}

			if (!found)
			{
				LOGMSG_F("SCSI_TLS_CMD_CLOSE[%d] no context", tls_id);
			}

			LOGMSG_F("SCSI_TLS_CMD_CLOSE[%d]", tls_id);

			scsiDev.status = GOOD;
			scsiDev.phase = STATUS;
			break;
		}
		}
		break;

	default:
		handled = 0;
	}


	return handled;
}

static void tls_engine(enum tls_engine_op op, struct tls_context_entry *tce, size_t len,
  const char *hostname)
{
	tls_engine_call.op = op;
	tls_engine_call.tce = tce;
	tls_engine_call.len = len;
	tls_engine_call.hostname = hostname;
	platform_run_on_core1(tls_engine_call_core1);
}

static void tls_engine_call_core1(void)
{
	br_ssl_engine_context *eng = &tls_engine_call.tce->sc.eng;

	switch (tls_engine_call.op) {
	case TLS_OP_CLIENT_RESET:
		br_ssl_client_reset(&tls_engine_call.tce->sc, tls_engine_call.hostname, 0);
		break;
	case TLS_OP_RECVREC_ACK:
		br_ssl_engine_recvrec_ack(eng, tls_engine_call.len);
		break;
	case TLS_OP_RECVAPP_ACK:
		br_ssl_engine_recvapp_ack(eng, tls_engine_call.len);
		break;
	case TLS_OP_SENDREC_ACK:
		br_ssl_engine_sendrec_ack(eng, tls_engine_call.len);
		break;
	case TLS_OP_SENDAPP_ACK:
		br_ssl_engine_sendapp_ack(eng, tls_engine_call.len);
		break;
	case TLS_OP_FLUSH:
		br_ssl_engine_flush(eng, 0);
		break;
	case TLS_OP_CLOSE:
		br_ssl_engine_close(eng);
		break;
	}
}

// civil_from_days, shifted to BearSSL's day 0 of 0000-01-01
static void tls_days_to_date(uint32_t days, unsigned *year, unsigned *month, unsigned *day)
{
	uint32_t z = days - 60;
	uint32_t era = z / 146097;
	uint32_t doe = z - era * 146097;
	uint32_t yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
	uint32_t doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
	uint32_t mp = (5 * doy + 2) / 153;

	*day = doy - (153 * mp + 2) / 5 + 1;
	*month = mp < 10 ? mp + 3 : mp - 9;
	*year = yoe + era * 400 + (*month <= 2);
}

static const struct {
	int err;
	const char *msg;
} tls_error_messages[] = {
	{ BR_ERR_BAD_PARAM, "bad parameter" },
	{ BR_ERR_BAD_STATE, "bad state" },
	{ BR_ERR_UNSUPPORTED_VERSION, "unsupported TLS version" },
	{ BR_ERR_BAD_VERSION, "server chose an unacceptable TLS version" },
	{ BR_ERR_BAD_LENGTH, "bad record length" },
	{ BR_ERR_TOO_LARGE, "record too large" },
	{ BR_ERR_BAD_MAC, "record MAC check failed" },
	{ BR_ERR_NO_RANDOM, "no random seed available" },
	{ BR_ERR_UNKNOWN_TYPE, "unknown record type" },
	{ BR_ERR_UNEXPECTED, "unexpected message" },
	{ BR_ERR_BAD_CCS, "bad ChangeCipherSpec message" },
	{ BR_ERR_BAD_ALERT, "bad alert message" },
	{ BR_ERR_BAD_HANDSHAKE, "bad handshake message" },
	{ BR_ERR_OVERSIZED_ID, "session ID too large" },
	{ BR_ERR_BAD_CIPHER_SUITE, "server chose an unsupported cipher suite" },
	{ BR_ERR_BAD_COMPRESSION, "server chose an unsupported compression" },
	{ BR_ERR_BAD_FRAGLEN, "bad fragment length" },
	{ BR_ERR_BAD_SECRENEG, "bad secure renegotiation" },
	{ BR_ERR_EXTRA_EXTENSION, "server sent an extra extension" },
	{ BR_ERR_BAD_SNI, "bad SNI extension" },
	{ BR_ERR_BAD_HELLO_DONE, "bad ServerHelloDone message" },
	{ BR_ERR_LIMIT_EXCEEDED, "internal limit exceeded" },
	{ BR_ERR_BAD_FINISHED, "Finished message check failed" },
	{ BR_ERR_RESUME_MISMATCH, "session resumption mismatch" },
	{ BR_ERR_INVALID_ALGORITHM, "server chose an unsupported algorithm" },
	{ BR_ERR_BAD_SIGNATURE, "bad server signature" },
	{ BR_ERR_WRONG_KEY_USAGE, "certificate key not usable for this handshake" },
	{ BR_ERR_NO_CLIENT_AUTH, "server requires client authentication" },
	{ BR_ERR_IO, "I/O error" },
	{ BR_ERR_X509_INVALID_VALUE, "certificate: invalid value" },
	{ BR_ERR_X509_TRUNCATED, "certificate: truncated" },
	{ BR_ERR_X509_EMPTY_CHAIN, "server sent no certificate" },
	{ BR_ERR_X509_INNER_TRUNC, "certificate: inner element truncated" },
	{ BR_ERR_X509_BAD_TAG_CLASS, "certificate: bad tag class" },
	{ BR_ERR_X509_BAD_TAG_VALUE, "certificate: bad tag value" },
	{ BR_ERR_X509_INDEFINITE_LENGTH, "certificate: indefinite length" },
	{ BR_ERR_X509_EXTRA_ELEMENT, "certificate: extra element" },
	{ BR_ERR_X509_UNEXPECTED, "certificate: unexpected element" },
	{ BR_ERR_X509_NOT_CONSTRUCTED, "certificate: expected constructed element" },
	{ BR_ERR_X509_NOT_PRIMITIVE, "certificate: expected primitive element" },
	{ BR_ERR_X509_PARTIAL_BYTE, "certificate: partial byte in bit string" },
	{ BR_ERR_X509_BAD_BOOLEAN, "certificate: bad boolean" },
	{ BR_ERR_X509_OVERFLOW, "certificate: value overflow" },
	{ BR_ERR_X509_BAD_DN, "certificate: bad distinguished name" },
	{ BR_ERR_X509_BAD_TIME, "certificate: bad time" },
	{ BR_ERR_X509_UNSUPPORTED, "certificate: unsupported feature" },
	{ BR_ERR_X509_LIMIT_EXCEEDED, "certificate: limit exceeded" },
	{ BR_ERR_X509_WRONG_KEY_TYPE, "certificate: wrong key type" },
	{ BR_ERR_X509_BAD_SIGNATURE, "certificate: bad signature" },
	{ BR_ERR_X509_TIME_UNKNOWN, "current time unknown, cannot verify certificate" },
	{ BR_ERR_X509_EXPIRED, "certificate expired" },
	{ BR_ERR_X509_DN_MISMATCH, "certificate: issuer/subject name mismatch" },
	{ BR_ERR_X509_BAD_SERVER_NAME, "certificate does not match server name" },
	{ BR_ERR_X509_CRITICAL_EXTENSION, "certificate: unknown critical extension" },
	{ BR_ERR_X509_NOT_CA, "certificate: issuer is not a CA" },
	{ BR_ERR_X509_FORBIDDEN_KEY_USAGE, "certificate: forbidden key usage" },
	{ BR_ERR_X509_WEAK_PUBLIC_KEY, "certificate: public key too weak" },
	{ BR_ERR_X509_NOT_TRUSTED, "certificate not trusted" },
};

static const struct {
	unsigned alert;
	const char *msg;
} tls_alert_messages[] = {
	{ 0, "close notify" },
	{ 10, "unexpected message" },
	{ 20, "bad record MAC" },
	{ 40, "handshake failure" },
	{ 42, "bad certificate" },
	{ 43, "unsupported certificate" },
	{ 44, "certificate revoked" },
	{ 45, "certificate expired" },
	{ 46, "certificate unknown" },
	{ 47, "illegal parameter" },
	{ 48, "unknown CA" },
	{ 49, "access denied" },
	{ 50, "decode error" },
	{ 51, "decrypt error" },
	{ 70, "protocol version" },
	{ 71, "insufficient security" },
	{ 80, "internal error" },
	{ 90, "user canceled" },
	{ 100, "no renegotiation" },
	{ 110, "unsupported extension" },
	{ 112, "unrecognized name" },
};

static void tls_error_message(struct tls_context_entry *tce, int err, char *buf, size_t len)
{
	unsigned year, month, day;

	if (err == BR_ERR_OK)
	{
		buf[0] = '\0';
		return;
	}

	if (err == BR_ERR_X509_EXPIRED && tce->dates.bad_found)
	{
		uint32_t now_days = tce->xc.days, now_sec = tce->xc.seconds;

		if (now_days < tce->dates.bad_notbefore_days ||
		  (now_days == tce->dates.bad_notbefore_days && now_sec < tce->dates.bad_notbefore_seconds))
		{
			tls_days_to_date(tce->dates.bad_notbefore_days, &year, &month, &day);
			snprintf(buf, len, "certificate not valid until %04u-%02u-%02u", year, month, day);
		}
		else
		{
			tls_days_to_date(tce->dates.bad_notafter_days, &year, &month, &day);
			snprintf(buf, len, "certificate expired on %04u-%02u-%02u", year, month, day);
		}
		return;
	}

	if (err >= BR_ERR_RECV_FATAL_ALERT && err < BR_ERR_SEND_FATAL_ALERT * 2)
	{
		unsigned alert = err & 0xff;
		const char *which = (err & BR_ERR_SEND_FATAL_ALERT) ? "sent" : "received";

		for (size_t i = 0; i < sizeof(tls_alert_messages) / sizeof(tls_alert_messages[0]); i++)
		{
			if (tls_alert_messages[i].alert == alert)
			{
				snprintf(buf, len, "%s fatal alert: %s", which, tls_alert_messages[i].msg);
				return;
			}
		}
		snprintf(buf, len, "%s fatal alert %u", which, alert);
		return;
	}

	for (size_t i = 0; i < sizeof(tls_error_messages) / sizeof(tls_error_messages[0]); i++)
	{
		if (tls_error_messages[i].err == err)
		{
			snprintf(buf, len, "%s", tls_error_messages[i].msg);
			return;
		}
	}

	snprintf(buf, len, "TLS error %d", err);
}

static int tls_time_cmp(uint32_t d1, uint32_t s1, uint32_t d2, uint32_t s2)
{
	if (d1 != d2)
		return d1 < d2 ? -1 : 1;
	if (s1 != s2)
		return s1 < s2 ? -1 : 1;
	return 0;
}

static void dates_start_chain(const br_x509_class **ctx, const char *server_name)
{
	struct br_x509_dates_context *dc = (struct br_x509_dates_context *)ctx;
	dc->bad_found = false;
	dc->xc->vtable->start_chain(&dc->xc->vtable, server_name);
}

static void dates_start_cert(const br_x509_class **ctx, uint32_t length)
{
	struct br_x509_dates_context *dc = (struct br_x509_dates_context *)ctx;
	br_x509_decoder_init(&dc->dc, NULL, NULL);
	dc->xc->vtable->start_cert(&dc->xc->vtable, length);
}

static void dates_append(const br_x509_class **ctx, const unsigned char *buf, size_t len)
{
	struct br_x509_dates_context *dc = (struct br_x509_dates_context *)ctx;
	br_x509_decoder_push(&dc->dc, buf, len);
	dc->xc->vtable->append(&dc->xc->vtable, buf, len);
}

static void dates_end_cert(const br_x509_class **ctx)
{
	struct br_x509_dates_context *dc = (struct br_x509_dates_context *)ctx;

	// Dates are set even if the decoder later failed on the public key
	if (!dc->bad_found && (dc->dc.notafter_days != 0 || dc->dc.notbefore_days != 0) &&
	  (dc->xc->days != 0 || dc->xc->seconds != 0))
	{
		if (tls_time_cmp(dc->xc->days, dc->xc->seconds, dc->dc.notbefore_days, dc->dc.notbefore_seconds) < 0 ||
		  tls_time_cmp(dc->xc->days, dc->xc->seconds, dc->dc.notafter_days, dc->dc.notafter_seconds) > 0)
		{
			dc->bad_found = true;
			dc->bad_notbefore_days = dc->dc.notbefore_days;
			dc->bad_notbefore_seconds = dc->dc.notbefore_seconds;
			dc->bad_notafter_days = dc->dc.notafter_days;
			dc->bad_notafter_seconds = dc->dc.notafter_seconds;
		}
	}

	dc->xc->vtable->end_cert(&dc->xc->vtable);
}

static unsigned dates_end_chain(const br_x509_class **ctx)
{
	struct br_x509_dates_context *dc = (struct br_x509_dates_context *)ctx;
	return dc->xc->vtable->end_chain(&dc->xc->vtable);
}

static const br_x509_pkey *dates_get_pkey(const br_x509_class *const *ctx, unsigned *usages)
{
	const struct br_x509_dates_context *dc = (const struct br_x509_dates_context *)ctx;
	return dc->xc->vtable->get_pkey(&dc->xc->vtable, usages);
}

void br_x509_dates_init(struct br_x509_dates_context *ctx, br_x509_minimal_context *xc)
{
	static const br_x509_class br_x509_dates_vtable = {
		sizeof(struct br_x509_dates_context),
		dates_start_chain,
		dates_start_cert,
		dates_append,
		dates_end_cert,
		dates_end_chain,
		dates_get_pkey
	};

	memset(ctx, 0, sizeof(*ctx));
	ctx->vtable = &br_x509_dates_vtable;
	ctx->xc = xc;
}

// BearSSL doesn't define an insecure decoder, so we make one ourselves from
// the simple parser.  It generates the issuer and subject hashes and the SHA1
// fingerprint, only one (or none!) of which will be used to "verify" the
// certificate.

// callback for the x509_minimal subject DN
static void insecure_subject_dn_append(void *ctx, const void *buf, size_t len)
{
	struct br_x509_insecure_context *xc = (struct br_x509_insecure_context *)ctx;
	br_sha256_update(&xc->sha256_subject, buf, len);
}

// callback on the first byte of any certificate
static void insecure_start_chain(const br_x509_class **ctx, const char *server_name)
{
	struct br_x509_insecure_context *xc = (struct br_x509_insecure_context *)ctx;
	br_x509_decoder_init(&xc->ctx, insecure_subject_dn_append, xc);
	xc->done_cert = false;
	br_sha1_init(&xc->sha1_cert);
	br_sha256_init(&xc->sha256_subject);
	(void)server_name;
}

// callback for each certificate present in the chain (but only operates on the
// first one by design)
static void insecure_start_cert(const br_x509_class **ctx, uint32_t length) {
	(void) ctx;
	(void) length;
}

// callback for each byte stream in the chain; only process first cert
static void insecure_append(const br_x509_class **ctx, const unsigned char *buf, size_t len)
{
	struct br_x509_insecure_context *xc = (struct br_x509_insecure_context *)ctx;
	// don't process anything but the first certificate in the chain
	if (!xc->done_cert) {
		br_sha1_update(&xc->sha1_cert, buf, len);
		br_x509_decoder_push(&xc->ctx, (const void*)buf, len);
	}
}

// callback on individual cert end
static void insecure_end_cert(const br_x509_class **ctx) {
	struct br_x509_insecure_context *xc = (struct br_x509_insecure_context *)ctx;
	xc->done_cert = true;
}

// callback when complete chain has been parsed; return 0 on validation success, !0 on validation error
static unsigned insecure_end_chain(const br_x509_class **ctx)
{
	char res[20];

	const struct br_x509_insecure_context *xc = (const struct br_x509_insecure_context *)ctx;
	if (!xc->done_cert)
	{
		LOGMSG_F("insecure_end_chain: no certificate seen", 0);
		return 1; // error
	}

	// Handle SHA1 fingerprint matching
	br_sha1_out(&xc->sha1_cert, res);
	if (xc->match_fingerprint && memcmp(res, xc->match_fingerprint, sizeof(res)))
	{
		LOGMSG_F("insecure_end_chain: fingerprint match failed", 0);
		return BR_ERR_X509_NOT_TRUSTED;
	}

	// default (no validation at all) or no errors in prior checks = success.
	return 0;
}

// return the public key from the validator (set by x509_minimal)
static const br_x509_pkey *insecure_get_pkey(const br_x509_class *const *ctx, unsigned *usages)
{
    const struct br_x509_insecure_context *xc = (const struct br_x509_insecure_context *)ctx;
    if (usages != NULL) {
      *usages = BR_KEYTYPE_KEYX | BR_KEYTYPE_SIGN; // I said we were insecure!
    }
    return &xc->ctx.pkey;
}

// set up the x509 insecure data structures for BearSSL core to use
void br_x509_insecure_init(struct br_x509_insecure_context *ctx)
{
    static const br_x509_class br_x509_insecure_vtable = {
		sizeof(struct br_x509_insecure_context),
		insecure_start_chain,
		insecure_start_cert,
		insecure_append,
		insecure_end_cert,
		insecure_end_chain,
		insecure_get_pkey
    };

    memset(ctx, 0, sizeof * ctx);
    ctx->vtable = &br_x509_insecure_vtable;
    ctx->done_cert = false;
    ctx->allow_self_signed = 1;
}

#endif
