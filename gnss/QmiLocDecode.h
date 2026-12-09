/*
 * EF60: decoder of the QMI LOC (v02) indications the GNSS HAL uses. Pure functions, no Android
 * dependency (tools/gnssdecodetest builds this file on the PC): TLV bytes in, plain structs out.
 *
 * The tree has no location_service_v02.h; the layouts are the ones of that IDL as far as they
 * are known, and the element size of the satellite list is confirmed by a measurement on the
 * device (TLV 0x10 of 505 bytes for 18 satellites = 1 + 18 * 28).
 *
 * Every decoder rejects the whole message when a TLV runs past the end of the message, when a
 * TLV this decoder reads has another length than its type, when a count does not match the
 * length, or when a mandatory TLV is missing. Unknown TLVs are skipped.
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include <string>
#include <vector>

namespace qmiloc {

// message ids (indications)
constexpr uint16_t kMsgEventPositionReport = 0x0024;
constexpr uint16_t kMsgEventGnssSvInfo = 0x0025;
constexpr uint16_t kMsgEventNmea = 0x0026;
constexpr uint16_t kMsgEventEngineState = 0x002B;
constexpr uint16_t kMsgEventFixSessionState = 0x002C;

// QMI_LOC_REG_EVENTS event mask bits
constexpr uint64_t kEventMaskPositionReport = 1u << 0;
constexpr uint64_t kEventMaskGnssSvInfo = 1u << 1;
constexpr uint64_t kEventMaskNmea = 1u << 2;
constexpr uint64_t kEventMaskEngineState = 1u << 7;
constexpr uint64_t kEventMaskFixSessionState = 1u << 8;

constexpr uint8_t kQmiTypeRequest = 0;
constexpr uint8_t kQmiTypeResponse = 2;
constexpr uint8_t kQmiTypeIndication = 4;
constexpr size_t kQmiHeaderSize = 7;  // type, transaction (2), message (2), length (2)

enum class Result {
    OK = 0,
    TRUNCATED,          // a TLV (or the frame) runs past the end of the data
    BAD_LENGTH,         // a known TLV with a length that does not fit its type
    COUNT_MISMATCH,     // a list whose count does not match the TLV length
    MISSING_MANDATORY,  // a mandatory TLV is not there
    BAD_VALUE,          // a value outside of what the message allows
};
const char* resultName(Result);

struct Frame {
    uint8_t type = 0;
    uint16_t transaction = 0;
    uint16_t message = 0;
    const uint8_t* tlv = nullptr;
    size_t tlvLen = 0;
};
/* The 7 byte QMI header (no QMUX framing on QRTR). The length field decides; bytes after it
 * are ignored, a length beyond the datagram is TRUNCATED. */
Result parseFrame(const uint8_t* buf, size_t n, Frame* out);

// --- position report (0x0024) ---------------------------------------------------------------

constexpr uint32_t kSessionStatusSuccess = 0;     // final fix
constexpr uint32_t kSessionStatusInProgress = 1;  // intermediate report

enum PositionField : uint32_t {
    POS_LATITUDE = 1u << 0,
    POS_LONGITUDE = 1u << 1,
    POS_HOR_UNC_CIRCULAR = 1u << 2,
    POS_SPEED_HORIZONTAL = 1u << 3,
    POS_SPEED_UNC = 1u << 4,
    POS_ALTITUDE_ELLIPSOID = 1u << 5,
    POS_ALTITUDE_MSL = 1u << 6,
    POS_VERT_UNC = 1u << 7,
    POS_HEADING = 1u << 8,
    POS_HEADING_UNC = 1u << 9,
    POS_TECHNOLOGY_MASK = 1u << 10,
    POS_DOP = 1u << 11,
    POS_TIMESTAMP_UTC = 1u << 12,
    POS_SV_USED_LIST = 1u << 13,
};

constexpr size_t kSvUsedListMax = 80;

struct PositionReport {
    uint32_t sessionStatus = 0;  // TLV 0x01
    uint8_t sessionId = 0;       // TLV 0x02
    uint32_t fields = 0;         // PositionField bits: which optional TLVs were in the message

    double latitude = 0;              // 0x10, degrees
    double longitude = 0;             // 0x11, degrees
    float horUncCircular = 0;         // 0x12, m
    float speedHorizontal = 0;        // 0x18, m/s
    float speedUnc = 0;               // 0x19, m/s
    float altitudeWrtEllipsoid = 0;   // 0x1A, m
    float altitudeWrtMeanSeaLevel = 0;// 0x1B, m
    float vertUnc = 0;                // 0x1C, m
    float heading = 0;                // 0x20, degrees
    float headingUnc = 0;             // 0x21, degrees
    uint32_t technologyMask = 0;      // 0x23
    float pdop = 0, hdop = 0, vdop = 0;  // 0x24
    uint64_t timestampUtcMs = 0;      // 0x25
    std::vector<uint16_t> svUsed;     // 0x2C, in the numbering of gnssSvId
};
Result decodePositionReport(const uint8_t* tlv, size_t len, PositionReport* out);

// --- satellite report (0x0025) --------------------------------------------------------------

// validMask of one satellite: which of its fields hold a value
enum SvValid : uint32_t {
    SV_VALID_SYSTEM = 1u << 0,
    SV_VALID_GNSS_SVID = 1u << 1,
    SV_VALID_HEALTH_STATUS = 1u << 2,
    SV_VALID_PROCESS_STATUS = 1u << 3,
    SV_VALID_SVINFO_MASK = 1u << 4,
    SV_VALID_ELEVATION = 1u << 5,
    SV_VALID_AZIMUTH = 1u << 6,
    SV_VALID_SNR = 1u << 7,
};

enum SvSystem : uint32_t {
    SV_SYSTEM_GPS = 1,
    SV_SYSTEM_GALILEO = 2,
    SV_SYSTEM_SBAS = 3,
    SV_SYSTEM_COMPASS = 4,
    SV_SYSTEM_GLONASS = 5,
    SV_SYSTEM_BDS = 6,
    SV_SYSTEM_QZSS = 7,
};

enum SvProcessStatus : uint32_t {
    SV_STATUS_IDLE = 1,
    SV_STATUS_SEARCH = 2,
    SV_STATUS_TRACK = 3,
};

constexpr uint8_t kSvInfoHasEphemeris = 1u << 0;
constexpr uint8_t kSvInfoHasAlmanac = 1u << 1;

constexpr size_t kSvInfoSize = 28;

struct SvInfo {
    uint32_t validMask = 0;
    uint32_t system = 0;
    uint16_t gnssSvId = 0;
    uint8_t healthStatus = 0;
    uint32_t svStatus = 0;
    uint8_t svInfoMask = 0;
    float elevation = 0;  // degrees
    float azimuth = 0;    // degrees
    float snr = 0;        // dB-Hz
};

struct SvReport {
    uint8_t altitudeAssumed = 0;  // TLV 0x01
    bool hasSvList = false;       // TLV 0x10 was in the message
    std::vector<SvInfo> svList;
};
Result decodeSvReport(const uint8_t* tlv, size_t len, SvReport* out);

// --- NMEA (0x0026), engine state (0x002B), fix session state (0x002C) -----------------------

/* TLV 0x01: the sentence, without a length prefix and with or without a terminating NUL. */
Result decodeNmea(const uint8_t* tlv, size_t len, std::string* out);

constexpr uint32_t kEngineStateOn = 1;
constexpr uint32_t kEngineStateOff = 2;
Result decodeEngineState(const uint8_t* tlv, size_t len, uint32_t* state);

constexpr uint32_t kFixSessionStarted = 1;
constexpr uint32_t kFixSessionFinished = 2;
Result decodeFixSessionState(const uint8_t* tlv, size_t len, uint32_t* state);

// --- satellite numbers ----------------------------------------------------------------------

enum class Constellation { UNKNOWN, GPS, SBAS, GLONASS, QZSS, BEIDOU, GALILEO };

/*
 * QMI gnssSvId -> the number the Android GNSS HAL wants for that constellation:
 *   GPS      1..32      -> 1..32
 *   GLONASS  65..96     -> 1..32 (orbital slot; Android documents 1..25)
 *   SBAS     120..158   -> as is
 *   QZSS     193..200   -> as is
 *   BDS      201..237   -> 1..37
 *   Galileo  301..336   -> 1..36
 * false: unknown system, or a number outside of the range of its system (the satellite is not
 * reported then, nothing is made up).
 */
bool toAndroidSv(uint32_t system, uint16_t gnssSvId, Constellation* constellation, int* svid);

}  // namespace qmiloc
