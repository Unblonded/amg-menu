#include "uds/Ic204KeyAlgo.h"

// Bit-exact port of UnlockECU's IC204 provider (Security/IC204.cs). The byte
// permutations, LFSR taps, salt transform and Feistel-like rounds are kept
// verbatim; see that file for the step-by-step commentary. Validated against the
// known seed/key vectors in the safety tests.
namespace ic204 {
namespace {

// UDS SecurityAccess sub-function -> internal level (1..7) used by the rounds.
int udsToInternalLevel(int udsLevel) {
    switch (udsLevel) {
        case 0x01: return 1;
        case 0x03: return 3;
        case 0x09: return 5;
        case 0x0D: return 7;
        default:   return (udsLevel + 1) / 2;
    }
}

// Right-rotate `length` bytes (a contiguous bitfield) by 1 bit; the LSB of the
// previous byte becomes the MSB of the next, wrapping around.
void rotateRightArray(uint8_t* buf, int length) {
    if (length == 0 || length > 8) return;
    int carries[8];
    for (int i = 0; i < length; i++) carries[i] = buf[i] & 1;
    for (int i = 0; i < length; i++) {
        int carryIdx = (i == 0) ? length - 1 : i - 1;
        uint8_t shifted = (uint8_t)((buf[i] >> 1) & 0x7F);
        if (carries[carryIdx] != 0) shifted |= 0x80;
        buf[i] = shifted;
    }
}

// Rotate `count` times. The count must be captured up front: the rotate mutates
// the field, and for several call sites the byte the count is derived from lives
// inside that field, so re-reading it mid-loop would drift the count.
void rotateRight(uint8_t* buf, int length, int count) {
    for (int r = 0; r < count; r++) rotateRightArray(buf, length);
}

// Generate the 8-byte LFSR initial state from the salt alone (FUN_00180bd2).
void saltTransform(const uint8_t* salt, uint8_t* output) {
    uint8_t local[0x14] = {0};
    for (int i = 0; i < 8; i++) local[0x0C + i] = salt[i];

    for (int i = 0; i < 4; i++) local[i] = local[0x10 + i];
    for (int i = 0; i < 4; i++) local[0x04 + i] = local[0x0C + i];
    for (int i = 0; i < 4; i++) local[0x08 + i] = local[i];

    uint8_t t0 = local[0x08], t1 = local[0x09], t2 = local[0x0A], t3 = local[0x0B];
    local[0x02] = t0; local[0x00] = t1; local[0x01] = t3; local[0x03] = t2;

    rotateRight(local + 0x00, 4, (t2 & 0x0F) + 1);
    rotateRight(local + 0x08, 4, (local[0x0B] & 0x0F) + 1);
    for (int i = 0; i < 4; i++) local[i] ^= local[0x08 + i];

    for (int i = 0; i < 4; i++) local[0x08 + i] = local[0x04 + i];
    t0 = local[0x08]; t1 = local[0x09]; t2 = local[0x0A]; t3 = local[0x0B];
    local[0x06] = t0; local[0x04] = t1; local[0x05] = t3; local[0x07] = t2;

    rotateRight(local + 0x04, 4, (local[0x0A] & 0x0F) + 1);
    rotateRight(local + 0x08, 4, (local[0x0B] & 0x0F) + 1);
    for (int i = 0; i < 4; i++) local[0x04 + i] ^= local[0x08 + i];

    for (int i = 0; i < 4; i++) local[0x10 + i] = local[i];
    for (int i = 0; i < 4; i++) local[0x0C + i] = local[0x04 + i];

    for (int i = 0; i < 8; i++) output[i] = local[0x0C + i];
}

// LFSR feedback: XOR 8 specific bit taps, write into bit 7 of ws[0x0F].
void computeLfsrFeedback(uint8_t* ws) {
    int fb = (ws[0x08] >> 3) & 1;
    fb ^= ws[0x09] & 1;
    fb ^= (ws[0x0A] >> 1) & 1;
    fb ^= (ws[0x0B] >> 7) & 1;
    fb ^= (ws[0x0C] >> 5) & 1;
    fb ^= (ws[0x0D] >> 2) & 1;
    fb ^= (ws[0x0E] >> 6) & 1;
    fb ^= (ws[0x0F] >> 4) & 1;
    ws[0x0F] = (uint8_t)((ws[0x0F] & 0x7F) | (fb << 7));
}

uint32_t le32Load(const uint8_t* buf) {
    return (uint32_t)buf[0] | ((uint32_t)buf[1] << 8) |
           ((uint32_t)buf[2] << 16) | ((uint32_t)buf[3] << 24);
}
void le32Store(uint8_t* buf, uint32_t val) {
    buf[0] = (uint8_t)(val & 0xFF);
    buf[1] = (uint8_t)((val >> 8) & 0xFF);
    buf[2] = (uint8_t)((val >> 16) & 0xFF);
    buf[3] = (uint8_t)((val >> 24) & 0xFF);
}

}  // namespace

std::optional<std::array<uint8_t, 8>> computeKey(const std::array<uint8_t, 8>& seed,
                                                 const std::array<uint8_t, 8>& salt,
                                                 int udsLevel) {
    int level = udsToInternalLevel(udsLevel);
    if (level < 1 || level > 7) return std::nullopt;

    // ws[0x00..07] working copy, ws[0x08..0F] LFSR state, ws[0x10..17] permuted seed.
    uint8_t ws[0x20] = {0};

    ws[0x10] = seed[7];
    ws[0x11] = seed[4];
    ws[0x12] = seed[3];
    ws[0x13] = seed[6];
    ws[0x14] = seed[5];
    ws[0x15] = seed[1];
    ws[0x16] = seed[0];
    ws[0x17] = seed[2];

    int lfsrCount = (ws[0x10 + level] & 0x07) + 2;

    uint8_t lfsrState[8];
    saltTransform(salt.data(), lfsrState);
    for (int i = 0; i < 8; i++) ws[0x08 + i] = lfsrState[i];

    for (int i = 0; i < lfsrCount; i++) {
        computeLfsrFeedback(ws);
        rotateRightArray(ws + 0x08, 8);
    }

    for (int i = 0; i < 8; i++) ws[0x00 + i] = ws[0x10 + i];

    for (int round = 0; round < 2; round++) {
        // Half-round A: uses ws[0x08..0B]
        for (int i = 0; i < 4; i++) ws[0x10 + i] ^= ws[0x14 + i];
        rotateRight(ws + 0x10, 4, (ws[level] & 0x03) + 1);
        le32Store(ws + 0x10, le32Load(ws + 0x10) + le32Load(ws + 0x08));
        for (int i = 0; i < 4; i++) ws[0x14 + i] = ws[0x00 + i];
        for (int i = 0; i < 8; i++) ws[0x00 + i] = ws[0x10 + i];

        // Half-round B: uses ws[0x0C..0F]
        for (int i = 0; i < 4; i++) ws[0x10 + i] ^= ws[0x14 + i];
        rotateRight(ws + 0x10, 4, (ws[level] & 0x03) + 1);
        le32Store(ws + 0x10, le32Load(ws + 0x10) + le32Load(ws + 0x0C));
        for (int i = 0; i < 4; i++) ws[0x14 + i] = ws[0x00 + i];
        for (int i = 0; i < 8; i++) ws[0x00 + i] = ws[0x10 + i];
    }

    std::array<uint8_t, 8> key{};
    key[0] = ws[3];
    key[1] = ws[5];
    key[2] = ws[6];
    key[3] = ws[1];
    key[4] = ws[0];
    key[5] = ws[7];
    key[6] = ws[4];
    key[7] = ws[2];
    return key;
}

}  // namespace ic204
