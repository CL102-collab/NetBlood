# Native browser transports

NetBlood imports the `webnet` transport and certificate generator from
[NNBuild d2efa76d667256b4f3b6991c6b5e2acfa17341a8](https://github.com/aabluedragon/nnbuild/tree/d2efa76d667256b4f3b6991c6b5e2acfa17341a8).
NNBuild distributes the transport code under [GPL version 2](../../../package/common/gpl-2.0.txt).
The bundled Mbed TLS, picotls and quicly directories retain their license
files and upstream revision notes.

A native host accepts WebTransport and WebRTC datagrams on its game UDP
port. Each transport hands the engine the same ENet datagrams it receives
from native players. The `USE_WEBNET=0` build option disables browser
transports. Use a clean build when changing this option.

The certificate key is shared by all hosts and is public. The built-in
certificates encrypt the transport without authenticating an individual
server. WebTransport uses a rolling set of short-lived certificates.
`platform/gen-webnet-certs.py` regenerates the certificate data, native hashes,
and matching browser pins together.
