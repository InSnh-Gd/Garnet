//
//  ipdiscovery.cpp
//  Garnet
//
//  See ipdiscovery.hpp for scope and the ROM this was validated against.
//

#include "ipdiscovery.hpp"

// binary_header (discovery.h): u32 signature, u16 version_major,
// u16 version_minor, u16 binary_checksum, u16 binary_size, then the
// table_info list (v1: at +12; v2: u16 num_tables u16 pad, list at +16).
static constexpr uint32_t kBinarySignature = 0x28211407;
// table_info: u16 offset (from binary start), u16 checksum, u16 size, u16 pad.
// Table index 0 is IP_DISCOVERY.
// ip_discovery_header: u32 "IPDS", u16 version, u16 size, u32 id,
// u16 num_dies, then die_info[16] {u16 die_id; u16 die_offset} — offsets
// relative to the *binary* start, not the table.
static constexpr uint32_t kIpdsSignature = 0x53445049; // "IPDS" LE

bool IpDiscovery::readU8(size_t off, uint8_t &v) const {
	if (off >= size) return false;
	v = data[off];
	return true;
}

bool IpDiscovery::readU16(size_t off, uint16_t &v) const {
	if (off > size || size - off < 2) return false;
	v = static_cast<uint16_t>(data[off] | (data[off + 1] << 8));
	return true;
}

bool IpDiscovery::readU32(size_t off, uint32_t &v) const {
	if (off > size || size - off < 4) return false;
	v = static_cast<uint32_t>(data[off]) |
	    (static_cast<uint32_t>(data[off + 1]) << 8) |
	    (static_cast<uint32_t>(data[off + 2]) << 16) |
	    (static_cast<uint32_t>(data[off + 3]) << 24);
	return true;
}

bool IpDiscovery::validateBinary(size_t offset) {
	uint16_t vmajor, checksum, binSize;
	if (!readU16(offset + 4, vmajor) || !readU16(offset + 8, checksum) ||
	    !readU16(offset + 10, binSize))
		return false;
	if ((vmajor != 1 && vmajor != 2) || binSize < 20 || binSize > size - offset)
		return false;

	// Checksum: 16-bit byte sum of everything after the checksum field.
	uint16_t sum = 0;
	for (size_t i = offset + 10; i < offset + binSize; i++)
		sum = static_cast<uint16_t>(sum + data[i]);
	if (sum != checksum)
		return false;

	// IP_DISCOVERY is table_list[0]; list position depends on header version.
	size_t tableList = offset + (vmajor == 2 ? 16 : 12);
	size_t directoryEnd = tableList + 8;
	if (vmajor == 2) {
		uint16_t tables;
		if (!readU16(offset + 12, tables) || tables == 0 ||
		    tables > (binSize - 16) / 8) return false;
		directoryEnd = tableList + static_cast<size_t>(tables) * 8;
	}
	uint16_t ipdOffset, ipdSize, ipdChecksum;
	if (!readU16(tableList, ipdOffset) || !readU16(tableList + 4, ipdSize) ||
	    !readU16(tableList + 2, ipdChecksum) || ipdOffset < directoryEnd - offset ||
	    ipdSize < 80 || ipdOffset > binSize || ipdSize > binSize - ipdOffset)
		return false;

	size_t ipd = offset + ipdOffset;
	uint32_t sig;
	uint16_t numDies, version, innerSize;
	if (!readU32(ipd, sig) || sig != kIpdsSignature || !readU16(ipd + 4, version) ||
	    version < 1 || version > 4 || !readU16(ipd + 6, innerSize) || innerSize < 80 ||
	    innerSize > ipdSize || !readU16(ipd + 12, numDies) || numDies == 0 || numDies > 16)
		return false;
	sum = 0;
	for (size_t i = ipd; i < ipd + ipdSize; ++i)
		sum = static_cast<uint16_t>(sum + data[i]);
	if (sum != ipdChecksum) return false;

	// Both supported RDNA4 chips use die zero. All record reads stay within its table region.
	uint16_t dieOffset = 0;
	for (uint16_t i = 0; i < numDies; ++i) {
		uint16_t id, pos;
		if (!readU16(ipd + 14 + 4u * i, id) || !readU16(ipd + 16 + 4u * i, pos)) return false;
		if (id == 0) {
			if (dieOffset != 0) return false;
			dieOffset = pos;
		}
	}
	if (dieOffset < ipdOffset + 80 || dieOffset > ipdOffset + innerSize - 4) return false;

	size_t die = offset + dieOffset;
	size_t end = ipd + innerSize;
	for (uint16_t i = 0; i < numDies; ++i) {
		uint16_t pos;
		if (!readU16(ipd + 16 + 4u * i, pos)) return false;
		if (pos > dieOffset && offset + pos < end) end = offset + pos;
	}
	uint16_t nips, dieId;
	if (end - die < 4 || !readU16(die, dieId) || dieId != 0 ||
	    !readU16(die + 2, nips) || nips == 0 || nips > 256)
		return false;
	const bool wide = version == 4 && (data[ipd + 78] & 1u) != 0;
	size_t p = die + 4;
	for (uint16_t i = 0; i < nips; ++i) {
		if (p > end || end - p < 8) return false;
		const size_t bytes = 8 + static_cast<size_t>(data[p + 3]) * (wide ? 8 : 4);
		if (bytes > end - p) return false;
		p += bytes;
	}

	binBase = offset;
	binLength = binSize;
	dieBase = die;
	dieEnd = end;
	numIps = nips;
	wideBases = wide;
	return true;
}

bool IpDiscovery::init(const uint8_t *buffer, size_t bufferSize) {
	data = buffer;
	size = bufferSize;
	valid = false;
	binBase = binLength = dieBase = dieEnd = 0;
	numIps = 0;
	wideBases = false;
	if (!data || size < 512)
		return false;

	// The binary is not alignment-guaranteed within a flash dump (this ROM:
	// 0x34900); scan for the signature on 4-byte steps.
	for (size_t off = 0; off + 512 <= size; off += 4) {
		uint32_t sig;
		if (readU32(off, sig) && sig == kBinarySignature && validateBinary(off)) {
			valid = true;
			return true;
		}
	}
	return false;
}

bool IpDiscovery::ipAt(uint16_t index, IpEntry &out) const {
	if (!valid || index >= numIps)
		return false;

	// ip_v3/v4 with 32-bit bases: u16 hw_id, u8 instance, u8 num_base,
	// u8 major, u8 minor, u8 revision, u8 sub/variant, u32 bases[].
	// Walk the variable-size records to the requested index.
	size_t p = dieBase + 4;
	for (uint16_t i = 0; ; i++) {
		if (p > dieEnd || dieEnd - p < 8) return false;
		uint16_t hwId;
		uint8_t inst, nbase, major, minor, rev;
		if (!readU16(p, hwId) || !readU8(p + 2, inst) || !readU8(p + 3, nbase) ||
		    !readU8(p + 4, major) || !readU8(p + 5, minor) || !readU8(p + 6, rev))
			return false;

		if (i == index) {
			out.hwId = hwId;
			out.instance = inst;
			out.major = major;
			out.minor = minor;
			out.revision = rev;
			out.numBases = nbase < MaxBases ? nbase : MaxBases;
			for (uint8_t b = 0; b < out.numBases; b++)
				if (!readU32(p + 8 + (wideBases ? 8u : 4u) * b, out.bases[b]))
					return false;
			// Linux amdgpu_discovery_reg_base_init discards the ASIC-specific high bits.
			if (wideBases)
				for (uint8_t b = 0; b < out.numBases; ++b) out.bases[b] &= 0x3fffffffu;
			return true;
		}
		p += 8 + (wideBases ? 8u : 4u) * nbase;
	}
}

bool IpDiscovery::findIp(uint16_t hwId, uint8_t instance, IpEntry &out) const {
	for (uint16_t i = 0; i < numIps; i++) {
		if (!ipAt(i, out))
			return false;
		if (out.hwId == hwId && out.instance == instance)
			return true;
	}
	return false;
}

bool IpDiscovery::readTable(uint16_t index, uint16_t length, size_t &start) const {
	uint16_t version, count = 4;
	if (!readU16(binBase + 4, version)) return false;
	const size_t directory = binBase + (version == 2 ? 16 : 12);
	if ((version == 2 && !readU16(binBase + 12, count)) || index >= count)
		return false;
	const size_t end = directory + size_t(count) * 8;
	if (end > binBase + binLength) return false;
	const size_t entry = directory + size_t(index) * 8;
	uint16_t offset, expected, declared, ipdOffset, ipdSize;
	if (!readU16(entry, offset) || !readU16(entry + 2, expected) ||
	    !readU16(entry + 4, declared) || declared != length ||
	    offset < end - binBase || offset > binLength || length > binLength - offset ||
	    !readU16(directory, ipdOffset) || !readU16(directory + 4, ipdSize) ||
	    (offset < ipdOffset + ipdSize && ipdOffset < offset + length)) return false;
	start = binBase + offset;
	uint16_t sum = 0;
	for (size_t byte = start; byte < start + length; ++byte)
		sum = static_cast<uint16_t>(sum + data[byte]);
	return sum == expected;
}

bool IpDiscovery::readVcn5(VcnInfo &out) const {
	out = {};
	if (!valid) return false;
	VcnInfo video {};
	uint8_t present = 0;
	IpEntry ip {};
	for (uint16_t index = 0; index < numIps; ++index) {
		if (!ipAt(index, ip)) return false;
		if (ip.hwId != HwVcn) continue;
		if (ip.instance >= VcnInfo::MaxInstances || ip.numBases < 5 ||
		    ip.major != 5 || ip.minor != 0 || (ip.revision & 0x3f) != 0)
			return false;
		const uint8_t bit = 1u << ip.instance;
		if (present & bit) return false;
		present |= bit;
		auto &instance = video.instances[ip.instance];
		instance.ip = ip;
		instance.ip.revision &= 0x3f;
		instance.directionDisableMask = ip.revision & 0xc0;
	}
	if (!present) return false;

	constexpr uint16_t harvestSize = 8 + 32 * 4;
	constexpr uint16_t infoSize = 16 + VcnInfo::MaxInstances * 16 + 16;
	size_t harvest, info;
	if (!readTable(2, harvestSize, harvest) || !readTable(3, infoSize, info) ||
	    (harvest < info + infoSize && info < harvest + harvestSize)) return false;
	uint32_t signature, sizeBytes, count;
	uint16_t major, minor;
	if (!readU32(harvest, signature) || signature != 0x56524148 ||
	    !readU32(info, signature) || signature != 0x004e4356 ||
	    !readU16(info + 4, major) || major != 1 || !readU16(info + 6, minor) || minor != 0 ||
	    !readU32(info + 8, sizeBytes) || sizeBytes != infoSize ||
	    !readU32(info + 12, count) || count > VcnInfo::MaxInstances) return false;

	for (size_t entry = harvest + 8; entry < harvest + harvestSize; entry += 4) {
		uint16_t id;
		if (!readU16(entry, id)) return false;
		if (!id) break;
		if (id != HwVcn) continue;
		const uint8_t instance = data[entry + 2];
		if (instance >= VcnInfo::MaxInstances) return false;
		const uint8_t bit = 1u << instance;
		if (!(present & bit) || (video.harvestMask & bit)) return false;
		video.harvestMask |= bit;
	}
	uint8_t fused = 0;
	for (uint32_t index = 0; index < count; ++index) {
		const size_t entry = info + 16 + index * 16;
		uint32_t instance, mask;
		if (!readU32(entry, instance) || instance >= VcnInfo::MaxInstances ||
		    !readU32(entry + 4, mask)) return false;
		const uint8_t bit = 1u << instance;
		if (!(present & bit) || (fused & bit)) return false;
		fused |= bit;
		video.instances[instance].codecDisableMask = mask;
	}
	if (fused != present) return false;
	video.activeMask = present & ~video.harvestMask;
	for (unsigned instance = 0; instance < VcnInfo::MaxInstances; ++instance)
		if (video.activeMask & (1u << instance)) ++video.numInstances;
	out = video;
	return true;
}

bool IpDiscovery::regByteOffset(uint16_t hwId, uint8_t instance, uint8_t segment,
                                uint32_t regDwordOffset, uint32_t &byteOffset) const {
	IpEntry ip;
	if (!findIp(hwId, instance, ip) || segment >= ip.numBases)
		return false;
	const uint64_t dword = static_cast<uint64_t>(ip.bases[segment]) + regDwordOffset;
	if (dword > UINT32_MAX / 4u) return false;
	byteOffset = static_cast<uint32_t>(dword * 4);
	return true;
}
