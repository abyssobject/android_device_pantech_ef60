/*
 * EF60: decoder of the QMI LOC (v02) indications the GNSS HAL uses, see QmiLocDecode.h.
 * No Android dependency.
 */

#include "QmiLocDecode.h"

#include <string.h>

namespace qmiloc {
namespace {

uint16_t rd16(const uint8_t* p) {
    return static_cast<uint16_t>(p[0] | p[1] << 8);
}

uint32_t rd32(const uint8_t* p) {
    return static_cast<uint32_t>(p[0]) | static_cast<uint32_t>(p[1]) << 8 |
           static_cast<uint32_t>(p[2]) << 16 | static_cast<uint32_t>(p[3]) << 24;
}

uint64_t rd64(const uint8_t* p) {
    return static_cast<uint64_t>(rd32(p)) | static_cast<uint64_t>(rd32(p + 4)) << 32;
}

float rdFloat(const uint8_t* p) {
    const uint32_t u = rd32(p);
    float f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

double rdDouble(const uint8_t* p) {
    const uint64_t u = rd64(p);
    double d;
    memcpy(&d, &u, sizeof(d));
    return d;
}

/*
 * Walks the TLVs; fn(type, value, length) returns OK to go on. TRUNCATED when a TLV header or
 * value does not fit into the rest of the message.
 */
template <class F>
Result forEachTlv(const uint8_t* tlv, size_t len, F fn) {
    size_t o = 0;
    while (o < len) {
        if (len - o < 3) return Result::TRUNCATED;
        const size_t l = rd16(tlv + o + 1);
        if (l > len - o - 3) return Result::TRUNCATED;
        const Result r = fn(tlv[o], tlv + o + 3, l);
        if (r != Result::OK) return r;
        o += 3 + l;
    }
    return Result::OK;
}

/* one mandatory enum in TLV 0x01 (engine state, fix session state) */
Result decodeStateTlv(const uint8_t* tlv, size_t len, uint32_t* state) {
    bool have = false;
    const Result r = forEachTlv(tlv, len, [&](uint8_t t, const uint8_t* v, size_t l) {
        if (t == 0x01) {
            if (l != 4) return Result::BAD_LENGTH;
            *state = rd32(v);
            have = true;
        }
        return Result::OK;
    });
    if (r != Result::OK) return r;
    return have ? Result::OK : Result::MISSING_MANDATORY;
}

}  // namespace

const char* resultName(Result r) {
    switch (r) {
        case Result::OK: return "ok";
        case Result::TRUNCATED: return "truncated";
        case Result::BAD_LENGTH: return "bad TLV length";
        case Result::COUNT_MISMATCH: return "count does not match the length";
        case Result::MISSING_MANDATORY: return "mandatory TLV missing";
        case Result::BAD_VALUE: return "bad value";
    }
    return "?";
}

Result parseFrame(const uint8_t* buf, size_t n, Frame* out) {
    if (n < kQmiHeaderSize) return Result::TRUNCATED;
    const size_t l = rd16(buf + 5);
    if (l > n - kQmiHeaderSize) return Result::TRUNCATED;
    out->type = buf[0];
    out->transaction = rd16(buf + 1);
    out->message = rd16(buf + 3);
    out->tlv = buf + kQmiHeaderSize;
    out->tlvLen = l;
    return Result::OK;
}

Result decodePositionReport(const uint8_t* tlv, size_t len, PositionReport* out) {
    PositionReport p;
    bool haveStatus = false, haveId = false;

    auto f32 = [&p](PositionField bit, float* dst, const uint8_t* v, size_t l) {
        if (l != 4) return Result::BAD_LENGTH;
        *dst = rdFloat(v);
        p.fields |= bit;
        return Result::OK;
    };

    const Result r = forEachTlv(tlv, len, [&](uint8_t t, const uint8_t* v, size_t l) {
        switch (t) {
            case 0x01:
                if (l != 4) return Result::BAD_LENGTH;
                p.sessionStatus = rd32(v);
                haveStatus = true;
                return Result::OK;
            case 0x02:
                if (l != 1) return Result::BAD_LENGTH;
                p.sessionId = v[0];
                haveId = true;
                return Result::OK;
            case 0x10:
                if (l != 8) return Result::BAD_LENGTH;
                p.latitude = rdDouble(v);
                p.fields |= POS_LATITUDE;
                return Result::OK;
            case 0x11:
                if (l != 8) return Result::BAD_LENGTH;
                p.longitude = rdDouble(v);
                p.fields |= POS_LONGITUDE;
                return Result::OK;
            case 0x12: return f32(POS_HOR_UNC_CIRCULAR, &p.horUncCircular, v, l);
            case 0x18: return f32(POS_SPEED_HORIZONTAL, &p.speedHorizontal, v, l);
            case 0x19: return f32(POS_SPEED_UNC, &p.speedUnc, v, l);
            case 0x1A: return f32(POS_ALTITUDE_ELLIPSOID, &p.altitudeWrtEllipsoid, v, l);
            case 0x1B: return f32(POS_ALTITUDE_MSL, &p.altitudeWrtMeanSeaLevel, v, l);
            case 0x1C: return f32(POS_VERT_UNC, &p.vertUnc, v, l);
            case 0x20: return f32(POS_HEADING, &p.heading, v, l);
            case 0x21: return f32(POS_HEADING_UNC, &p.headingUnc, v, l);
            case 0x23:
                if (l != 4) return Result::BAD_LENGTH;
                p.technologyMask = rd32(v);
                p.fields |= POS_TECHNOLOGY_MASK;
                return Result::OK;
            case 0x24:
                if (l != 12) return Result::BAD_LENGTH;
                p.pdop = rdFloat(v);
                p.hdop = rdFloat(v + 4);
                p.vdop = rdFloat(v + 8);
                p.fields |= POS_DOP;
                return Result::OK;
            case 0x25:
                if (l != 8) return Result::BAD_LENGTH;
                p.timestampUtcMs = rd64(v);
                p.fields |= POS_TIMESTAMP_UTC;
                return Result::OK;
            case 0x2C: {
                if (l < 1) return Result::BAD_LENGTH;
                const size_t count = v[0];
                if (l != 1 + count * 2) return Result::COUNT_MISMATCH;
                if (count > kSvUsedListMax) return Result::BAD_VALUE;
                p.svUsed.clear();
                for (size_t i = 0; i < count; ++i) p.svUsed.push_back(rd16(v + 1 + i * 2));
                p.fields |= POS_SV_USED_LIST;
                return Result::OK;
            }
            default:
                return Result::OK;
        }
    });
    if (r != Result::OK) return r;
    if (!haveStatus || !haveId) return Result::MISSING_MANDATORY;
    *out = std::move(p);
    return Result::OK;
}

Result decodeSvReport(const uint8_t* tlv, size_t len, SvReport* out) {
    SvReport s;
    bool haveAltitudeAssumed = false;

    const Result r = forEachTlv(tlv, len, [&](uint8_t t, const uint8_t* v, size_t l) {
        if (t == 0x01) {
            if (l != 1) return Result::BAD_LENGTH;
            s.altitudeAssumed = v[0];
            haveAltitudeAssumed = true;
        } else if (t == 0x10) {
            if (l < 1) return Result::BAD_LENGTH;
            const size_t count = v[0];
            if (l != 1 + count * kSvInfoSize) return Result::COUNT_MISMATCH;
            s.svList.clear();
            s.svList.reserve(count);
            for (size_t i = 0; i < count; ++i) {
                const uint8_t* e = v + 1 + i * kSvInfoSize;
                SvInfo sv;
                sv.validMask = rd32(e);
                sv.system = rd32(e + 4);
                sv.gnssSvId = rd16(e + 8);
                sv.healthStatus = e[10];
                sv.svStatus = rd32(e + 11);
                sv.svInfoMask = e[15];
                sv.elevation = rdFloat(e + 16);
                sv.azimuth = rdFloat(e + 20);
                sv.snr = rdFloat(e + 24);
                s.svList.push_back(sv);
            }
            s.hasSvList = true;
        }
        return Result::OK;
    });
    if (r != Result::OK) return r;
    if (!haveAltitudeAssumed) return Result::MISSING_MANDATORY;
    *out = std::move(s);
    return Result::OK;
}

Result decodeNmea(const uint8_t* tlv, size_t len, std::string* out) {
    bool have = false;
    const Result r = forEachTlv(tlv, len, [&](uint8_t t, const uint8_t* v, size_t l) {
        if (t == 0x01) {
            while (l > 0 && v[l - 1] == 0) --l;
            out->assign(reinterpret_cast<const char*>(v), l);
            have = true;
        }
        return Result::OK;
    });
    if (r != Result::OK) return r;
    if (!have) return Result::MISSING_MANDATORY;
    if (out->empty() || (*out)[0] != '$' || out->find('\0') != std::string::npos) {
        return Result::BAD_VALUE;
    }
    return Result::OK;
}

Result decodeEngineState(const uint8_t* tlv, size_t len, uint32_t* state) {
    uint32_t v = 0;
    const Result r = decodeStateTlv(tlv, len, &v);
    if (r != Result::OK) return r;
    if (v != kEngineStateOn && v != kEngineStateOff) return Result::BAD_VALUE;
    *state = v;
    return Result::OK;
}

Result decodeFixSessionState(const uint8_t* tlv, size_t len, uint32_t* state) {
    uint32_t v = 0;
    const Result r = decodeStateTlv(tlv, len, &v);
    if (r != Result::OK) return r;
    if (v != kFixSessionStarted && v != kFixSessionFinished) return Result::BAD_VALUE;
    *state = v;
    return Result::OK;
}

bool toAndroidSv(uint32_t system, uint16_t id, Constellation* constellation, int* svid) {
    switch (system) {
        case SV_SYSTEM_GPS:
            if (id < 1 || id > 32) return false;
            *constellation = Constellation::GPS;
            *svid = id;
            return true;
        case SV_SYSTEM_GLONASS:
            // The interface documents 65..96, but this modem (MSM8974, measured with
            // tools/loc_probe) numbers GLONASS by slot, 1..24. Either way it is the slot.
            if (id >= 1 && id <= 32) {
                *svid = id;
            } else if (id >= 65 && id <= 96) {
                *svid = id - 64;
            } else {
                return false;
            }
            *constellation = Constellation::GLONASS;
            return true;
        case SV_SYSTEM_SBAS:
            if (id < 120 || id > 158) return false;
            *constellation = Constellation::SBAS;
            *svid = id;
            return true;
        case SV_SYSTEM_QZSS:
            if (id < 193 || id > 200) return false;
            *constellation = Constellation::QZSS;
            *svid = id;
            return true;
        case SV_SYSTEM_COMPASS:
        case SV_SYSTEM_BDS:
            if (id < 201 || id > 237) return false;
            *constellation = Constellation::BEIDOU;
            *svid = id - 200;
            return true;
        case SV_SYSTEM_GALILEO:
            if (id < 301 || id > 336) return false;
            *constellation = Constellation::GALILEO;
            *svid = id - 300;
            return true;
        default:
            return false;
    }
}

}  // namespace qmiloc
