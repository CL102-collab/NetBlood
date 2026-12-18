#!/usr/bin/env python3
"""Write the certificates NNBuild hosts use for players who join from a web browser.

    python3 platform/gen-webnet-certs.py

A browser will only open a WebRTC or WebTransport connection to a server whose
certificate it can check. A game host has no certificate from an authority: it
is a home computer with an IP address. Both browser interfaces allow the page
to name the expected certificate by its SHA-256 hash instead, so every NNBuild
host uses the same built-in certificates and the web build carries their
hashes. A player then needs nothing but the host's address.

This gives no proof of who the host is (the private key is public, here in the
repository), which is exactly what a plain UDP connection to a game host gives.
The connection is still encrypted against casual listening.

WebRTC takes one long-lived certificate. WebTransport refuses a certificate
that is valid for more than 14 days, so there is one per 10-day window, each
valid for 13 days, for the years ahead; the host uses the one for today.

The outputs are generated files and are committed: a host and a web build must
hold the same certificates. Running this again changes nothing that exists.
The key and the WebRTC certificate are taken from the existing output, and the
WebTransport certificates are signed without randomness, so the same key gives
the same certificates every time. Run it again to add years (YEARS below);
builds made before then keep working until their own list runs out. Only when
the output files are missing is a new key made, and then no earlier build can
connect to a new one.

Outputs (in source/build/src):
    webnet_certs_hashes.inc   the certificate hashes
    webnet_certs_data.inc     the key and the certificates (hosts only)
The matching browser pins go in website/browser/native-transport-certs.js.
"""
import base64
import datetime
import hashlib
import os
import re
import sys
import textwrap

from cryptography import x509
from cryptography.hazmat.primitives import hashes, serialization
from cryptography.hazmat.primitives.asymmetric import ec
from cryptography.x509.oid import NameOID

BASE = datetime.datetime(2026, 11, 1, tzinfo=datetime.timezone.utc)   # start of window 0
PERIOD_DAYS = 10            # a new certificate every 10 days
BEFORE_DAYS = 1             # valid from one day before its window (clocks differ)
VALID_DAYS = 13             # WebTransport's limit is 14
YEARS = 10

here = os.path.dirname(os.path.abspath(__file__))
out_dir = os.path.join(here, '..', 'source', 'build', 'src')

data_path = os.path.join(out_dir, 'webnet_certs_data.inc')


def existing(array):
    """The bytes of a table in the existing output, or None."""
    try:
        text = open(data_path).read()
    except OSError:
        return None
    found = re.search(r'\b%s\[\d+\] = \{(.*?)\};' % array, text, re.S)
    return bytes(int(b, 16) for b in re.findall(r'0x([0-9a-f]{2})', found.group(1))) if found else None


old_key = existing('webnet_key_raw')
if old_key:
    key = ec.derive_private_key(int.from_bytes(old_key, 'big'), ec.SECP256R1())
else:
    key = ec.generate_private_key(ec.SECP256R1())
name = x509.Name([x509.NameAttribute(NameOID.COMMON_NAME, 'nnbuild')])


def certificate(serial, not_before, not_after, alt_name):
    builder = (x509.CertificateBuilder()
               .subject_name(name).issuer_name(name)
               .public_key(key.public_key())
               .serial_number(serial)
               .not_valid_before(not_before).not_valid_after(not_after))
    # Chrome reads the certificate of a WebTransport server that is named by
    # hash with a parser that refuses a certificate without any extension, and
    # reports "certificate unknown". Which extension does not matter; this is
    # the alternative name every web server's certificate carries.
    if alt_name:
        builder = builder.add_extension(x509.SubjectAlternativeName([x509.DNSName('nnbuild')]), critical=False)
    # Signed without randomness (RFC 6979): the same key and content always
    # give the same certificate, so a later run reproduces every earlier one.
    cert = builder.sign(key, hashes.SHA256(), ecdsa_deterministic=True)
    return cert.public_bytes(serialization.Encoding.DER)


def c_bytes(data, indent='    '):
    lines = []
    for i in range(0, len(data), 16):
        lines.append(indent + ', '.join('0x%02x' % b for b in data[i:i + 16]) + ',')
    return '\n'.join(lines)


def c_base64(data, indent='    '):
    text = base64.b64encode(data).decode('ascii')
    return '\n'.join(indent + '"' + text[i:i + 100] + '"' for i in range(0, len(text), 100))


rtc = old_key and existing('webnet_rtc_cert_der')
if not rtc:
    rtc = certificate(1, datetime.datetime(2026, 1, 1, tzinfo=datetime.timezone.utc),
                      datetime.datetime(2126, 1, 1, tzinfo=datetime.timezone.utc), False)

count = YEARS * 366 // PERIOD_DAYS
wt = []
for i in range(count):
    start = BASE + datetime.timedelta(days=i * PERIOD_DAYS)
    wt.append(certificate(1000 + i, start - datetime.timedelta(days=BEFORE_DAYS),
                          start - datetime.timedelta(days=BEFORE_DAYS) + datetime.timedelta(days=VALID_DAYS), True))

raw_key = key.private_numbers().private_value.to_bytes(32, 'big')
public = key.public_key().public_bytes(serialization.Encoding.X962, serialization.PublicFormat.UncompressedPoint)
sec1 = key.private_bytes(serialization.Encoding.DER, serialization.PrivateFormat.TraditionalOpenSSL,
                         serialization.NoEncryption())

head = '// Written by platform/gen-webnet-certs.py; see that file. Do not edit.\n'

with open(os.path.join(out_dir, 'webnet_certs_hashes.inc'), 'w') as f:
    f.write(head)
    f.write('// SHA-256 of the certificates hosts show to web browsers.\n\n')
    f.write('#define WEBNET_WT_CERT_BASE %dLL   // %s, the start of window 0 (seconds since 1970, UTC)\n'
            % (int(BASE.timestamp()), BASE.strftime('%Y-%m-%d')))
    f.write('#define WEBNET_WT_CERT_PERIOD %d   // seconds per window (%d days)\n' % (PERIOD_DAYS * 86400, PERIOD_DAYS))
    f.write('#define WEBNET_WT_CERT_COUNT %d   // windows; the last one ends %s\n\n'
            % (count, (BASE + datetime.timedelta(days=count * PERIOD_DAYS)).strftime('%Y-%m-%d')))
    f.write('static const unsigned char webnet_rtc_cert_sha256[32] = {\n%s\n};\n\n' % c_bytes(hashlib.sha256(rtc).digest()))
    f.write('static const unsigned char webnet_wt_cert_sha256[WEBNET_WT_CERT_COUNT][32] = {\n')
    for der in wt:
        f.write('    { %s },\n' % ', '.join('0x%02x' % b for b in hashlib.sha256(der).digest()))
    f.write('};\n')

with open(data_path, 'w') as f:
    f.write(head)
    f.write('// The key and certificates hosts show to web browsers. The key is public on\n'
            '// purpose: see platform/gen-webnet-certs.py for why that is acceptable.\n\n')
    f.write('// The P-256 private key as its 32-byte number, its public point (04 || X || Y),\n'
            '// and the same key as a SEC1 "EC PRIVATE KEY" structure.\n')
    f.write('static const unsigned char webnet_key_raw[32] = {\n%s\n};\n\n' % c_bytes(raw_key))
    f.write('static const unsigned char webnet_key_public[65] = {\n%s\n};\n\n' % c_bytes(public))
    f.write('static const unsigned char webnet_key_sec1[%d] = {\n%s\n};\n\n' % (len(sec1), c_bytes(sec1)))
    f.write('// The WebRTC certificate (DER).\n')
    f.write('static const unsigned char webnet_rtc_cert_der[%d] = {\n%s\n};\n\n' % (len(rtc), c_bytes(rtc)))
    f.write('// The WebTransport certificates (DER), one after another, as base64 text;\n'
            '// webnet_wt_cert_len[i] is the length of certificate i.\n')
    f.write('static const unsigned short webnet_wt_cert_len[WEBNET_WT_CERT_COUNT] = {\n')
    for i in range(0, count, 20):
        f.write('    ' + ', '.join(str(len(d)) for d in wt[i:i + 20]) + ',\n')
    f.write('};\n\n')
    f.write('static const char webnet_wt_cert_base64[] =\n%s;\n' % c_base64(b''.join(wt)))

browser_path = os.path.join(here, '..', 'website', 'browser', 'native-transport-certs.js')
browser_wt_hashes = b''.join(hashlib.sha256(der).digest() for der in wt)
with open(browser_path, 'w') as f:
    f.write(head)
    f.write('// The built-in certificates encrypt transport without authenticating game hosts.\n')
    f.write('export const rtcFingerprint = "%s";\n' % ':'.join('%02X' % b for b in hashlib.sha256(rtc).digest()))
    f.write('const wtHashes = Uint8Array.from(atob(`\n%s\n`), byte => byte.charCodeAt(0));\n'
            % '\n'.join(textwrap.wrap(base64.b64encode(browser_wt_hashes).decode('ascii'), 96)))
    f.write('''
export function webTransportPins(now = Date.now()) {
  const window = Math.floor((now / 1000 - %d) / %d);
  const pins = [];
  for (let i = Math.max(0, window - 1); i <= window + 1 && i * 32 < wtHashes.length; ++i) {
    pins.push({algorithm: "sha-256", value: wtHashes.slice(i * 32, (i + 1) * 32)});
  }
  return pins;
}
''' % (int(BASE.timestamp()), PERIOD_DAYS * 86400))

print('%s; wrote %d WebTransport certificates (%d bytes), last window ends %s'
      % ('kept the existing key and WebRTC certificate' if old_key else 'made a NEW key',
         count, sum(len(d) for d in wt), (BASE + datetime.timedelta(days=count * PERIOD_DAYS)).date()))
print('WebRTC certificate SHA-256: ' + ':'.join('%02X' % b for b in hashlib.sha256(rtc).digest()))
