// The fixed names a host and a web page use to open a WebRTC data channel
// between them with no signalling server in between.
//
// Two WebRTC ends normally trade these through a server before they connect.
// Here every host uses the same ones, so a page that knows a host's address
// knows all it needs. They are not secrets: they only tell a connection attempt
// that is meant for an NNBuild host from stray traffic.
//
// platform/web/webnet-rtc.js holds the same values. Change both together.

#pragma once

// ICE "username fragment" and password of every host. ICE wants at least 4 and
// 22 characters, of letters, digits, '+' and '/'.
#define WEBNET_RTC_ICE_UFRAG "nnbuild"
#define WEBNET_RTC_ICE_PWD "nnbuildnnbuildnnbuildnnbuild"

// The SCTP port number both ends use inside the connection (a=sctp-port).
#define WEBNET_RTC_SCTP_PORT 5000

// The data channel: made by both ends without negotiation, with this number,
// unordered, and with no retransmissions.
#define WEBNET_RTC_CHANNEL_ID 0
