// Game datagrams over a browser connection: the wrapping both ends share.
//
// A WebRTC data channel and a WebTransport session each carry datagrams of
// about 1100 bytes at most. The game normally stays below that, but one of its
// messages can be larger on its own (it then goes out as one large UDP packet
// between native players). So that nothing depends on message sizes, every
// datagram on a browser connection starts with one byte:
//
//   0            the rest is a whole game datagram
//   1            the rest is one piece of a game datagram that was cut up:
//                  2 bytes  number of the datagram (so pieces can be matched)
//                  1 byte   which piece, from 0
//                  1 byte   how many pieces
//                  then the piece
//   2            not a game datagram. From the page: "what kind of program are
//                you?", asked when its connection opens. From the host: the
//                answer, two more bytes: the size of a pointer in the host
//                program (4 or 8), and 1 if the match is already running, 0
//                if the host is still waiting for its players. A player can
//                only join a running match on a host of its own kind (the
//                match's state is sent as a saved game, and those differ), and
//                the web version comes as both kinds. Asking first lets the
//                page load the right one, or give up, before it takes a
//                player's place in the match.
//
// Pieces can be lost or arrive out of order, like any datagram. A datagram
// with a missing piece is given up when newer ones have pushed it out; the
// game's own layer sends its content again, as it does for any lost datagram.
//
// This header is used by the host (webnet.cpp) and by the web build
// (mmulti.cpp), so that the two sides cannot disagree.

#pragma once

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "webnet.h"

enum
{
    WEBNET_FRAG_WHOLE = 0,
    WEBNET_FRAG_PIECE = 1,
    WEBNET_FRAG_HELLO = 2,

    WEBNET_FRAG_HEADER = 5,                                    // the longest prefix
    WEBNET_FRAG_PIECE_MAX = WEBNET_MAX_DATAGRAM - WEBNET_FRAG_HEADER,
    WEBNET_FRAG_MAX_PIECES = 16,
    WEBNET_FRAG_LARGEST = WEBNET_FRAG_PIECE_MAX * WEBNET_FRAG_MAX_PIECES,   // the largest game datagram carried
    WEBNET_FRAG_SLOTS = 4,                                     // datagrams being put together at once, per peer
};

// The largest game datagram that travels whole. mmulti.cpp packs up to this
// much into one datagram for a browser player.
#define WEBNET_GAME_DATAGRAM (WEBNET_MAX_DATAGRAM - 1)

// Cuts a game datagram into what goes on the browser connection. `emit` is
// called once per datagram to send. Returns false when the datagram is too
// large to carry at all.
template <typename Emit>
static inline bool webnet_frag_send(uint16_t *nextNumber, const void *data, size_t size, Emit emit)
{
    uint8_t out[WEBNET_MAX_DATAGRAM];
    auto const bytes = (const uint8_t *)data;

    if (size <= WEBNET_GAME_DATAGRAM)
    {
        out[0] = WEBNET_FRAG_WHOLE;
        memcpy(out + 1, bytes, size);
        emit(out, size + 1);
        return true;
    }

    if (size > WEBNET_FRAG_LARGEST)
        return false;

    size_t const pieces = (size + WEBNET_FRAG_PIECE_MAX - 1) / WEBNET_FRAG_PIECE_MAX;
    uint16_t const number = (*nextNumber)++;

    for (size_t i = 0; i < pieces; ++i)
    {
        size_t const offset = i * WEBNET_FRAG_PIECE_MAX;
        size_t const length = size - offset < WEBNET_FRAG_PIECE_MAX ? size - offset : (size_t)WEBNET_FRAG_PIECE_MAX;
        out[0] = WEBNET_FRAG_PIECE;
        out[1] = (uint8_t)(number & 255);
        out[2] = (uint8_t)(number >> 8);
        out[3] = (uint8_t)i;
        out[4] = (uint8_t)pieces;
        memcpy(out + WEBNET_FRAG_HEADER, bytes + offset, length);
        emit(out, length + WEBNET_FRAG_HEADER);
    }
    return true;
}

// Puts received pieces back together, for one peer.
struct webnet_frag_receiver
{
    struct slot
    {
        bool used;
        uint16_t number;
        uint8_t pieces;
        uint16_t have;                       // one bit per piece received
        uint32_t age;                        // when it was started, to pick the oldest
        uint16_t lastLength;                 // length of the last piece
        uint8_t data[WEBNET_FRAG_LARGEST];
    };

    slot slots[WEBNET_FRAG_SLOTS];
    uint32_t clock;

    // Takes one datagram from the browser connection. When it completes a game
    // datagram, `deliver` is called with it.
    template <typename Deliver>
    void receive(const void *data, size_t size, Deliver deliver)
    {
        auto const bytes = (const uint8_t *)data;
        if (size < 1)
            return;

        if (bytes[0] == WEBNET_FRAG_WHOLE)
        {
            deliver(bytes + 1, size - 1);
            return;
        }

        if (bytes[0] != WEBNET_FRAG_PIECE || size <= WEBNET_FRAG_HEADER)
            return;

        uint16_t const number = (uint16_t)(bytes[1] | (bytes[2] << 8));
        unsigned const index = bytes[3], pieces = bytes[4];
        size_t const length = size - WEBNET_FRAG_HEADER;

        if (pieces < 2 || pieces > WEBNET_FRAG_MAX_PIECES || index >= pieces || length > WEBNET_FRAG_PIECE_MAX)
            return;
        // Every piece but the last is full.
        if (index + 1 < pieces && length != WEBNET_FRAG_PIECE_MAX)
            return;

        slot *s = nullptr, *oldest = &slots[0];
        for (auto &candidate : slots)
        {
            if (candidate.used && candidate.number == number && candidate.pieces == pieces)
            {
                s = &candidate;
                break;
            }
            if (!candidate.used || (oldest->used && candidate.age < oldest->age))
                oldest = &candidate;
        }
        if (!s)
        {
            s = oldest;   // a free slot, or the one started longest ago
            s->used = true;
            s->number = number;
            s->pieces = (uint8_t)pieces;
            s->have = 0;
            s->age = ++clock;
            s->lastLength = 0;
        }

        memcpy(s->data + index * WEBNET_FRAG_PIECE_MAX, bytes + WEBNET_FRAG_HEADER, length);
        s->have |= (uint16_t)(1u << index);
        if (index + 1 == pieces)
            s->lastLength = (uint16_t)length;

        if (s->have == (uint16_t)((1u << pieces) - 1))
        {
            s->used = false;
            deliver(s->data, (size_t)(pieces - 1) * WEBNET_FRAG_PIECE_MAX + s->lastLength);
        }
    }
};
