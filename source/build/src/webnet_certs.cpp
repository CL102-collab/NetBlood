// The built-in certificates a host shows to players who join from a web
// browser. See platform/gen-webnet-certs.py for what they are and why every
// host uses the same ones.

#include "webnet.h"

// The generated tables use the same names as the functions that hand them
// out, so they are kept in a namespace of their own.
namespace certdata
{
#include "webnet_certs_hashes.inc"
#include "webnet_certs_data.inc"
}

using namespace certdata;

webnet_blob webnet_key_raw(void) { return { certdata::webnet_key_raw, sizeof(certdata::webnet_key_raw) }; }
webnet_blob webnet_key_public(void) { return { certdata::webnet_key_public, sizeof(certdata::webnet_key_public) }; }
webnet_blob webnet_key_sec1(void) { return { certdata::webnet_key_sec1, sizeof(certdata::webnet_key_sec1) }; }
webnet_blob webnet_cert_rtc(void) { return { webnet_rtc_cert_der, sizeof(webnet_rtc_cert_der) }; }

// The WebTransport certificates are stored as base64 text. They are decoded
// once, into one buffer, with an offset per certificate.
static unsigned char wtCerts[(sizeof(webnet_wt_cert_base64) / 4) * 3];
static size_t wtCertOffset[WEBNET_WT_CERT_COUNT + 1];
static bool wtCertsReady;

static int base64_value(char c)
{
    if (c >= 'A' && c <= 'Z') return c - 'A';
    if (c >= 'a' && c <= 'z') return c - 'a' + 26;
    if (c >= '0' && c <= '9') return c - '0' + 52;
    if (c == '+') return 62;
    if (c == '/') return 63;
    return -1;
}

static void decode_wt_certs(void)
{
    size_t out = 0;
    unsigned int bits = 0;
    int have = 0;

    for (const char *p = webnet_wt_cert_base64; *p; ++p)
    {
        int const v = base64_value(*p);
        if (v < 0)
            continue;  // padding
        bits = (bits << 6) | (unsigned)v;
        have += 6;
        if (have >= 8)
        {
            have -= 8;
            wtCerts[out++] = (unsigned char)(bits >> have);
        }
    }

    size_t offset = 0;
    for (int i = 0; i < WEBNET_WT_CERT_COUNT; ++i)
    {
        wtCertOffset[i] = offset;
        offset += webnet_wt_cert_len[i];
    }
    wtCertOffset[WEBNET_WT_CERT_COUNT] = offset;
    wtCertsReady = (offset == out);
}

webnet_blob webnet_cert_wt(int64_t unixTime)
{
    if (!wtCertsReady)
        decode_wt_certs();

    int64_t const window = (unixTime - WEBNET_WT_CERT_BASE) / WEBNET_WT_CERT_PERIOD;
    if (!wtCertsReady || unixTime < WEBNET_WT_CERT_BASE || window >= WEBNET_WT_CERT_COUNT)
        return { nullptr, 0 };

    return { wtCerts + wtCertOffset[window], webnet_wt_cert_len[window] };
}
