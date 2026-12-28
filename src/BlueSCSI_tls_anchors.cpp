/*
 * Copyright (c) 2026 joshua stein <jcs@jcs.org>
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

/*
 * Load TLS trust anchors (root CA certificates) from .pem files in the tls/
 * directory on the SD card.
 */

#ifdef BLUESCSI_TLS

#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <SdFat.h>
#include "BlueSCSI_config.h"
#include "BlueSCSI_log.h"

#include <tls.h>

extern SdFs SD;

#ifndef TLS_TRUST_ANCHOR_MAX
#define TLS_TRUST_ANCHOR_MAX 128
#endif

#define TLS_ANCHOR_DN_MAX 512
#define TLS_ANCHOR_DIR "tls"

static br_x509_trust_anchor *sd_anchors = NULL;
static size_t sd_anchors_count = 0;

extern "C" {
const br_x509_trust_anchor *tls_trust_anchors = NULL;
size_t tls_trust_anchors_count = 0;
}

struct anchor_loader {
    br_x509_decoder_context xd;
    br_pem_decoder_context pd;
    unsigned char dn[TLS_ANCHOR_DN_MAX];
    size_t dn_len;
    bool dn_overflow;
    bool in_cert;
    unsigned char buf[512];
};

static void tls_free_anchors()
{
    for (size_t i = 0; i < sd_anchors_count; i++)
        free(sd_anchors[i].dn.data);

    free(sd_anchors);
    sd_anchors = NULL;
    sd_anchors_count = 0;

    tls_trust_anchors = NULL;
    tls_trust_anchors_count = 0;
}

static void tls_dn_append(void *ctx, const void *data, size_t len)
{
    anchor_loader *ld = (anchor_loader *)ctx;

    if (ld->dn_len + len > sizeof(ld->dn)) {
        ld->dn_overflow = true;
        return;
    }
    memcpy(ld->dn + ld->dn_len, data, len);
    ld->dn_len += len;
}

static void tls_x509_push(void *ctx, const void *data, size_t len)
{
    br_x509_decoder_push((br_x509_decoder_context *)ctx, data, len);
}

static void tls_begin_cert(anchor_loader *ld)
{
    ld->dn_len = 0;
    ld->dn_overflow = false;
    br_x509_decoder_init(&ld->xd, tls_dn_append, ld);
}

static bool tls_finish_cert(anchor_loader *ld, const char *filename)
{
    int err = br_x509_decoder_last_error(&ld->xd);
    const br_x509_pkey *pk = br_x509_decoder_get_pkey(&ld->xd);
    size_t key_len;
    unsigned char *mem;

    if (err != 0 || pk == NULL) {
        logmsg("---- TLS: ", filename, ": certificate decode error ", err);
        return false;
    }
    if (ld->dn_overflow) {
        logmsg("---- TLS: ", filename, ": subject DN too long, skipping");
        return false;
    }
    if (sd_anchors_count >= TLS_TRUST_ANCHOR_MAX) {
        logmsg("---- TLS: more than ", (int)TLS_TRUST_ANCHOR_MAX,
            " trust anchors, ignoring ", filename);
        return false;
    }

    if (pk->key_type == BR_KEYTYPE_RSA)
        key_len = pk->key.rsa.nlen + pk->key.rsa.elen;
    else if (pk->key_type == BR_KEYTYPE_EC)
        key_len = pk->key.ec.qlen;
    else {
        logmsg("---- TLS: ", filename, ": unsupported key type ",
            (int)pk->key_type);
        return false;
    }

    br_x509_trust_anchor *tas = (br_x509_trust_anchor *)realloc(sd_anchors,
        (sd_anchors_count + 1) * sizeof(*tas));
    mem = (unsigned char *)malloc(ld->dn_len + key_len);
    if (tas == NULL || mem == NULL) {
        if (tas != NULL)
            sd_anchors = tas;
        free(mem);
        logmsg("---- TLS: out of memory loading ", filename);
        return false;
    }
    sd_anchors = tas;

    br_x509_trust_anchor *ta = &tas[sd_anchors_count];
    memset(ta, 0, sizeof(*ta));

    memcpy(mem, ld->dn, ld->dn_len);
    ta->dn.data = mem;
    ta->dn.len = ld->dn_len;
    ta->flags = br_x509_decoder_isCA(&ld->xd) ? BR_X509_TA_CA : 0;
    ta->pkey.key_type = pk->key_type;

    unsigned char *key = mem + ld->dn_len;
    if (pk->key_type == BR_KEYTYPE_RSA) {
        memcpy(key, pk->key.rsa.n, pk->key.rsa.nlen);
        memcpy(key + pk->key.rsa.nlen, pk->key.rsa.e, pk->key.rsa.elen);
        ta->pkey.key.rsa.n = key;
        ta->pkey.key.rsa.nlen = pk->key.rsa.nlen;
        ta->pkey.key.rsa.e = key + pk->key.rsa.nlen;
        ta->pkey.key.rsa.elen = pk->key.rsa.elen;
    } else {
        memcpy(key, pk->key.ec.q, pk->key.ec.qlen);
        ta->pkey.key.ec.curve = pk->key.ec.curve;
        ta->pkey.key.ec.q = key;
        ta->pkey.key.ec.qlen = pk->key.ec.qlen;
    }

    sd_anchors_count++;
    return true;
}

static int tls_load_pem(anchor_loader *ld, FsFile &file, const char *filename)
{
    const unsigned char *p;
    size_t remaining, pushed;
    int loaded = 0;
    int len;

    ld->in_cert = false;
    br_pem_decoder_init(&ld->pd);

    while ((len = file.read(ld->buf, sizeof(ld->buf))) > 0) {
        p = ld->buf;
        remaining = len;

        while (remaining > 0) {
            pushed = br_pem_decoder_push(&ld->pd, p, remaining);
            p += pushed;
            remaining -= pushed;

            switch (br_pem_decoder_event(&ld->pd)) {
            case BR_PEM_BEGIN_OBJ:
                ld->in_cert = (strcmp(br_pem_decoder_name(&ld->pd),
                    "CERTIFICATE") == 0);
                if (ld->in_cert) {
                    tls_begin_cert(ld);
                    br_pem_decoder_setdest(&ld->pd, tls_x509_push, &ld->xd);
                } else {
                    br_pem_decoder_setdest(&ld->pd, NULL, NULL);
                }
                break;
            case BR_PEM_END_OBJ:
                if (ld->in_cert && tls_finish_cert(ld, filename))
                    loaded++;
                ld->in_cert = false;
                break;
            case BR_PEM_ERROR:
                logmsg("---- TLS: ", filename, ": PEM decode error");
                return loaded;
            }
        }
    }

    return loaded;
}

void tlsLoadTrustAnchors()
{
    char filename[MAX_FILE_PATH + 1];
    size_t len;
    int n;
    FsFile dir, file;

    tls_free_anchors();

    dir = SD.open(TLS_ANCHOR_DIR, O_RDONLY);
    if (!dir.isOpen() || !dir.isDir()) {
        logmsg("TLS: root certificate directory \"" TLS_ANCHOR_DIR "\" not "
            "found, certificate validation will fail");
        return;
    }

    anchor_loader *ld = (anchor_loader *)malloc(sizeof(anchor_loader));
    if (ld == NULL) {
        logmsg("TLS: out of memory loading root certificates");
        dir.close();
        return;
    }

    while (file.openNext(&dir, O_RDONLY)) {
        len = file.getName(filename, sizeof(filename));

        if (!file.isDir() && len > 4 &&
          strcasecmp(filename + len - 4, ".pem") == 0) {
            n = tls_load_pem(ld, file, filename);
            dbgmsg("---- TLS: loaded ", n, " root certificate",
                (n == 1 ? "" : "s"), " from ", filename);
        }
        file.close();
    }
    dir.close();
    free(ld);

    tls_trust_anchors = sd_anchors;
    tls_trust_anchors_count = sd_anchors_count;

    logmsg("TLS: loaded ", (int)tls_trust_anchors_count, " root certificate",
        (tls_trust_anchors_count == 1 ? "" : "s"));
}

#endif // BLUESCSI_TLS

/*
vim:et:ts=4:sw=4
*/
