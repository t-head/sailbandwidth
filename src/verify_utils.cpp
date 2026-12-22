/*
 * SPDX-FileCopyrightText: Copyright (c) 2025-2026 T-Head (Shanghai) Semiconductor Co., Ltd. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 * http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "verify_utils.h"
#ifdef MULTINODE
#include "multinode_pairs/pair_pattern.h"
#endif

#include <strings.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <cstdlib>
#include <ctime>
#include <fstream>
#include <functional>
#include <limits.h>
#include <ostream>
#include <utility>
#include <vector>

#include "error_handling.h"
#include "output.h"

namespace {

const unsigned long long kDefaultDumpSize = 100;  // bad values listed when SAILBW_DUMP_SIZE is unset
const unsigned long long kDumpSizeAll = ~0ULL;    // SAILBW_DUMP_SIZE=ALL sentinel
const size_t kMaxDumpReserve = 4096;              // cap of the up-front mismatch-list reservation
const unsigned long long kChunkElems = (128ULL * 1024 * 1024) / sizeof(unsigned int);  // host re-read chunk
const int kLabelWidth = 17;                       // aligns report / dump-header labels

struct VerifyMismatch {
    unsigned long long offset;
    unsigned int expected;
    unsigned int actual;
    unsigned int srcValue;   // source read back after the device check failed
    unsigned int initValue;  // verified buffer's pre-fill content
};

// Outcome of the host re-scan of the endpoint buffers.
struct VerifyScan {
    unsigned long long total = 0;
    VerifyMismatch first{};
    std::array<unsigned long long, 32> bitErrorCounts{};
    unsigned int flippedEver = 0;        // bits wrong in at least one bad value
    unsigned int flippedAlways = ~0u;    // bits wrong in every bad value
    unsigned long long srcOk = 0;        // source content verdict counts
    unsigned long long srcBad = 0;
    unsigned long long xferOk = 0;       // transfer verdict counts
    unsigned long long xferBad = 0;
    unsigned long long notWritten = 0;   // still holds the pre-fill sentinel
    bool srcReadable = false;            // source content is readable from its owning device
    // Compare only independent snapshots from locally owned endpoints.
    // A multi-process (multinode) run always has one endpoint remote, so it stays false and only the
    // top-level received-vs-expected comparison is reported.
    bool attributable = false;
    bool haveInitPattern = false;
    std::vector<VerifyMismatch> listed;
};

std::string hex8(unsigned int value) {
    std::stringstream s;
    s << "0x" << std::hex << std::setw(8) << std::setfill('0') << value;
    return s.str();
}

const char* skipWhitespace(const char* text) {
    while (std::isspace(static_cast<unsigned char>(*text))) ++text;
    return text;
}

struct VerificationSpec {
    std::vector<std::pair<int, int>> links;
    std::string error;
};

// Ids can be device ordinals or MPI ranks, and -P may leave a requested link untested.
std::string parseVerificationId(const char*& text, int& id) {
    char* end = nullptr;
    errno = 0;
    const long value = strtol(text, &end, 10);
    if (end == text) return "must be a decimal integer";
    if (value < 0 || *text == '-') return "must not have a minus sign";
    if (errno == ERANGE || value > INT_MAX) return "exceeds " + std::to_string(INT_MAX);

    id = static_cast<int>(value);
    text = skipWhitespace(end);
    return {};
}

VerificationSpec parseVerificationSpec(const char* spec) {
    if (spec == nullptr || *spec == '\0') return {};

    VerificationSpec result;
    const auto invalid = [&](const std::string& reason) {
        return VerificationSpec{{}, "Invalid SAILBW_VERIFY entry " +
                                    std::to_string(result.links.size() + 1) + " (" + reason + ")"};
    };
    const char* entry = skipWhitespace(spec);
    do {
        if (*entry == '\0' || *entry == ';') {
            return invalid("empty entry, expected <srcId>,<dstId>");
        }
        int srcId = 0;
        std::string error = parseVerificationId(entry, srcId);
        if (!error.empty()) return invalid("source id " + error);
        if (*entry != ',') return invalid("expected ',' between source and destination ids");

        int dstId = 0;
        entry = skipWhitespace(entry + 1);
        error = parseVerificationId(entry, dstId);
        if (!error.empty()) return invalid("destination id " + error);
        if (*entry != '\0' && *entry != ';') {
            return invalid("expected ';' or end of input after destination id");
        }
        result.links.emplace_back(srcId, dstId);
        if (*entry == '\0') break;
        entry = skipWhitespace(entry + 1);
    } while (*entry != '\0');
    std::sort(result.links.begin(), result.links.end());
    return result;
}

const VerificationSpec& verificationSpec() {
    static const VerificationSpec spec = parseVerificationSpec(getenv("SAILBW_VERIFY"));
    return spec;
}

bool faultMatchesLink(int linkSrcId, int linkDstId) {
    const auto& links = verificationSpec().links;
    return std::binary_search(links.begin(), links.end(), std::make_pair(linkSrcId, linkDstId));
}

#ifdef MULTINODE
std::string lookupByRank(const std::vector<std::string>& table, int rank) {
    if (rank < 0 || static_cast<size_t>(rank) >= table.size() || table[rank].empty()) {
        return "n/a";
    }
    return table[rank];
}
#endif

// PCI BDF of a link endpoint ("n/a" for host / unknown).
std::string endpointBdf(const MemcpyBuffer* buf) {
    if (!buf->isDeviceBuffer()) {
        return "n/a";
    }
#ifdef MULTINODE
    if (buf->getMPIRank() >= 0) {
        return lookupByRank(ppuBDFByRank, buf->getMPIRank());
    }
#endif
    return getDeviceBDF(buf->getBufferIdx());
}

std::string endpointHost(const MemcpyBuffer* buf) {
#ifdef MULTINODE
    if (buf->getMPIRank() >= 0) {
        return lookupByRank(ppuHostByRank, buf->getMPIRank());
    }
#endif
    return env->getHostname();
}

std::ostream& field(std::ostream& os, const char* prefix, const char* label) {
    return os << prefix << std::left << std::setw(kLabelWidth) << label << std::right << ": ";
}

// Whether this endpoint's memory can be read back from the device that owns the allocation. A read of
// a buffer owned elsewhere returns what a remote read gives, which cannot attribute a fault.
bool ownedLocally(const MemcpyBuffer* buf) {
    if (!buf->isDeviceBuffer()) {
        return true;  // host memory, read by the CPU
    }
#ifdef MULTINODE
    if (buf->getMPIRank() >= 0 && buf->getMPIRank() != worldRank) {
        return false;  // another rank owns it; every access travels over the fabric
    }
#endif
    return buf->getPrimaryCtx() != nullptr;
}

// Makes an endpoint's owning context current for the duration of the scope and restores the previous
// one afterwards, so a read of that endpoint is issued by the device that owns it.
class OwnerContextGuard {
 public:
    explicit OwnerContextGuard(const MemcpyBuffer* buf) {
        HGcontext owner = buf->getPrimaryCtx();
        if (owner == nullptr) {
            return;
        }
        HG_ASSERT(hgCtxGetCurrent(&previousCtx));
        if (owner != previousCtx) {
            HG_ASSERT(hgCtxSetCurrent(owner));
            restore = true;
        }
    }

    ~OwnerContextGuard() {
        if (restore) {
            HG_ASSERT(hgCtxSetCurrent(previousCtx));
        }
    }

    OwnerContextGuard(const OwnerContextGuard&) = delete;
    OwnerContextGuard& operator=(const OwnerContextGuard&) = delete;

 private:
    HGcontext previousCtx = nullptr;
    bool restore = false;
};

// Copies a slice of an endpoint's buffer into host memory through its owning context.
void readEndpointChunk(const MemcpyBuffer* buf, HGdeviceptr base, unsigned long long byteOffset,
                       void* host, size_t bytes) {
    if (!buf->isDeviceBuffer()) {
        std::memcpy(host, reinterpret_cast<const char*>(base) + byteOffset, bytes);
        return;
    }
    ASSERT(ownedLocally(buf));
    OwnerContextGuard ownerCtx(buf);
    HG_ASSERT(hgMemcpyAsync(reinterpret_cast<HGdeviceptr>(host),
                            reinterpret_cast<HGdeviceptr>(reinterpret_cast<char*>(base) + byteOffset),
                            bytes, HG_STREAM_PER_THREAD));
    HG_ASSERT(hgStreamSynchronize(HG_STREAM_PER_THREAD));
}

// Identity of the failing transfer (console report and dump header).
void writeIdentity(std::ostream& os, const char* prefix, const MemcpyBuffer* srcBuf,
                   const MemcpyBuffer* dstBuf, const std::string& sampleContext = std::string()) {
    field(os, prefix, "testcase") << currentTestcaseName << "\n";
    if (gSettings.stressRounds != 1) field(os, prefix, "stress round") << gSettings.stressRound << "\n";
    field(os, prefix, "transport") << srcBuf->getBufferString() << " -> "
                                   << dstBuf->getBufferString() << "\n";
    if (!sampleContext.empty()) {
        field(os, prefix, sampleContext.rfind("sample ", 0) == 0 ? "checkpoint" : "phase") << sampleContext << "\n";
    }
    field(os, prefix, "src") << "host=" << endpointHost(srcBuf) << "  rank=" << verifyLinkId(srcBuf)
                             << "  BDF=" << endpointBdf(srcBuf) << "\n";
    field(os, prefix, "dst") << "host=" << endpointHost(dstBuf) << "  rank=" << verifyLinkId(dstBuf)
                             << "  BDF=" << endpointBdf(dstBuf) << "\n";
#ifdef MULTINODE
    field(os, prefix, "reported by") << "host=" << env->getHostname() << "  rank=" << worldRank << "\n";
#endif
}

// The comparison kernel only signals a mismatch. Values and counts come from
// one subsequent readback and may be unavailable for a transient error.
void writeFirstMismatch(std::ostream& os, const char* prefix, const VerifyMismatch& first) {
    field(os, prefix, "first bad offset") << first.offset << " (word) / "
                                          << first.offset * sizeof(unsigned int) << " (byte)\n";
    field(os, prefix, "first expected") << hex8(first.expected) << "\n";
    field(os, prefix, "first actual") << hex8(first.actual) << "\n";
    field(os, prefix, "first xor") << hex8(first.expected ^ first.actual) << "\n";
}

// Mismatch statistics (console report and dump header).
void writeStats(std::ostream& os, const char* prefix, const VerifyScan& scan,
                unsigned long long numElements) {
    double totalMiB = static_cast<double>(numElements) * sizeof(unsigned int) / (1024.0 * 1024.0);
    double pct = 100.0 * static_cast<double>(scan.total) / static_cast<double>(numElements);
    field(os, prefix, "total values") << numElements << " (" << std::fixed << std::setprecision(2)
                                      << totalMiB << " MiB)\n";
    field(os, prefix, "bad values") << scan.total << " (" << std::setprecision(4) << pct << "%)\n";
    field(os, prefix, "flipped bits")
        << "ever=" << hex8(scan.flippedEver) << " always=" << hex8(scan.flippedAlways)
        << (scan.flippedEver == scan.flippedAlways ? "  (the same bit(s) in every bad value)" : "")
        << "\n";
    auto& counts = field(os, prefix, "bit error counts");
    for (size_t bit = 0; bit < scan.bitErrorCounts.size(); ++bit) {
        if (scan.bitErrorCounts[bit]) counts << " b" << bit << "=" << scan.bitErrorCounts[bit];
    }
    counts << "\n";
    // The source/transfer split is only meaningful when this process owns both endpoints; otherwise
    // the report stops at the received-vs-expected comparison above.
    if (scan.attributable) {
        field(os, prefix, "source content") << "OK=" << scan.srcOk << " BAD=" << scan.srcBad << "\n";
        field(os, prefix, "transfer") << "OK=" << scan.xferOk << " BAD=" << scan.xferBad;
        if (scan.haveInitPattern) {
            os << " NOT-WRITTEN=" << scan.notWritten;
        }
        os << "\n";
    }
}

// Compare the two snapshots without assuming when the source acquired its value.
const char* srcVerdict(const VerifyScan& scan, const VerifyMismatch& m) {
    if (!scan.srcReadable) {
        return "n/a";
    }
    return m.srcValue == m.expected ? "OK" : "BAD";
}

const char* transferVerdict(const VerifyScan& scan, const VerifyMismatch& m) {
    if (scan.haveInitPattern && m.actual == m.initValue) {
        return "NOT-WR";
    }
    if (!scan.srcReadable) {
        return "n/a";
    }
    return m.actual == m.srcValue ? "OK" : "BAD";
}

// Re-read both endpoints chunk by chunk, keeping the first listLimit mismatches for the dump. A
// device buffer is read through its owning context, so the values are what the two memories hold.
template <typename ExpectedWord>
VerifyScan scanVerifiedBuffer(const MemcpyBuffer* srcBuf, const MemcpyBuffer* verifiedBuf,
                              HGdeviceptr buffer,
                              ExpectedWord expectedWord, const unsigned int* hostInitPattern,
                              unsigned long long numElements, unsigned int numPatternElements,
                              unsigned long long listLimit, bool compareSource,
                              const std::function<void(const VerifyMismatch&)> &writeMismatch = {}) {
    VerifyScan scan;
    scan.haveInitPattern = hostInitPattern != nullptr;
    // The source is dropped from the comparison when it has no local mapping, when another rank owns
    // it, or when it is the verified buffer itself (the bidirectional split-warp copy rewrote it).
    HGdeviceptr srcBuffer = compareSource && ownedLocally(srcBuf) ? srcBuf->getBuffer() : 0;
    scan.srcReadable = srcBuffer != static_cast<HGdeviceptr>(0) && srcBuffer != buffer;
    // Remote or self-verified buffers only support an actual-versus-expected comparison.
    scan.attributable = scan.srcReadable && ownedLocally(verifiedBuf);
    if (listLimit != kDumpSizeAll) {
        scan.listed.reserve(std::min<size_t>(kMaxDumpReserve, static_cast<size_t>(listLimit)));
    }

    std::vector<unsigned int> chunk(std::min<unsigned long long>(kChunkElems, numElements));
    std::vector<unsigned int> srcChunk(scan.attributable ? chunk.size() : 0);
    for (unsigned long long base = 0; base < numElements; base += kChunkElems) {
        unsigned long long chunkElems = std::min<unsigned long long>(kChunkElems, numElements - base);
        unsigned long long byteOffset = base * sizeof(unsigned int);
        size_t chunkBytes = static_cast<size_t>(chunkElems * sizeof(unsigned int));

        readEndpointChunk(verifiedBuf, buffer, byteOffset, chunk.data(), chunkBytes);
        if (scan.attributable) {
            readEndpointChunk(srcBuf, srcBuffer, byteOffset, srcChunk.data(), chunkBytes);
        }

        for (unsigned long long k = 0; k < chunkElems; k++) {
            unsigned long long offset = base + k;
            unsigned int expected = expectedWord(offset);
            if (chunk[k] == expected) {
                continue;
            }
            VerifyMismatch m = {offset, expected, chunk[k],
                                scan.attributable ? srcChunk[k] : 0u,
                                scan.haveInitPattern ? hostInitPattern[offset % numPatternElements] : 0u};
            if (scan.total == 0) scan.first = m;
            scan.total++;
            const unsigned int diff = expected ^ m.actual;
            scan.flippedEver |= diff;
            scan.flippedAlways &= diff;
            for (size_t bit = 0; bit < scan.bitErrorCounts.size(); ++bit) {
                scan.bitErrorCounts[bit] += (diff >> bit) & 1u;
            }
            if (scan.attributable) {
                if (m.srcValue == expected) scan.srcOk++; else scan.srcBad++;
                if (scan.haveInitPattern && m.actual == m.initValue) {
                    scan.notWritten++;
                } else if (m.actual == m.srcValue) {
                    scan.xferOk++;
                } else {
                    scan.xferBad++;
                }
            }
            if (scan.listed.size() < listLimit) {
                scan.listed.push_back(m);
            }
            if (writeMismatch) writeMismatch(m);
        }
    }
    return scan;
}

// SAILBW_DUMP_SIZE=<N|ALL>, defaulting to kDefaultDumpSize.
unsigned long long parseDumpSize() {
    const char* spec = getenv("SAILBW_DUMP_SIZE");
    if (spec == nullptr) {
        return kDefaultDumpSize;
    }
    if (strcasecmp(spec, "ALL") == 0) {
        return kDumpSizeAll;
    }
    char* endp = nullptr;
    long value = strtol(spec, &endp, 10);
    return (endp != spec && value > 0) ? static_cast<unsigned long long>(value) : kDefaultDumpSize;
}

// Resolve SAILBW_DUMP_PATH (possibly empty or relative) to an absolute directory; each rank writes
// to its own node's filesystem.
std::string resolveDumpDir() {
    const char* spec = getenv("SAILBW_DUMP_PATH");
    std::string dir = spec != nullptr && spec[0] != '\0' ? std::string(spec) : std::string(".");
    char cwd[PATH_MAX];
    if (dir[0] == '/' || getcwd(cwd, sizeof(cwd)) == nullptr) {
        return dir;
    }
    return dir == "." ? std::string(cwd) : std::string(cwd) + "/" + dir;
}

// Both dump formats begin with the same transfer identity.
std::string openDumpFile(std::ofstream& file, const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                         int ppuId, unsigned long long firstOffset, const std::string& sampleContext = {},
                         const std::string& dumpTag = {}) {
    char timestamp[32] = {0};
    std::time_t now = std::time(nullptr);
    std::tm local = {};
    if (localtime_r(&now, &local) != nullptr) {
        std::strftime(timestamp, sizeof(timestamp), "%Y%m%d_%H%M%S", &local);
    }
    std::stringstream name;
    name << resolveDumpDir() << "/sailbw_dump_ppu" << ppuId;
#ifdef MULTINODE
    name << "_rank" << worldRank;
#endif
    if (dumpTag.empty()) name << "_off" << firstOffset;
    if (gSettings.stressRounds != 1) name << "_round" << gSettings.stressRound;
    name << "_" << timestamp << dumpTag << ".txt";
    const std::string path = name.str();
    file.open(path);
    if (file.is_open()) {
        file << "# sailbandwidth data-verification mismatch dump\n";
        writeIdentity(file, "# ", srcBuf, dstBuf, sampleContext);
    }
    return path;
}

bool finishDump(std::ofstream& file) {
    file.close();
    return file.good();
}

void writeDumpLegend(std::ostream& f, bool attributable) {
    f << "#\n"
      << "# each value is a 32-bit word; offset is the word index (byte = offset * 4)\n";
    if (!attributable) {
        f << "# columns: expected = value this word should have; actual = value received;\n"
          << "#          xor = expected^actual\n"
          << "#\n";
        return;
    }
    f << "# columns: expected = value this word should have; actual = value received;\n"
      << "#          src_content = value the source holds; xor = expected^actual; source/transfer\n"
      << "#          compare endpoint contents at readback, not the time of corruption\n"
      << "#\n"
      << "# how to read:\n"
      << "#   source=OK  transfer=BAD    -> the source matches, the destination differs\n"
      << "#   source=OK  transfer=NOT-WR -> the destination retained its prefill marker;\n"
      << "#                                 consistent with an unwritten destination\n"
      << "#   source=BAD transfer=OK     -> both endpoints contain the same unexpected value;\n"
      << "#                                 preparation may itself have used a peer link\n"
      << "#   source=BAD transfer=BAD    -> the two endpoints contain different unexpected values\n"
      << "#   flipped bits ever/always   -> ever: bits wrong in at least one value; always: bits\n"
      << "#                                 wrong in every value\n"
      << "#\n";
}

void writeVerificationContext(std::ostream& os, const char* prefix, ReportStage stage,
                              const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                              const MemcpyBuffer* verifiedBuf) {
    field(os, prefix, "verification stage") << verificationStageName(stage) << '\n';
    auto& identity = field(os, prefix, "verified buffer");
    if (stage != ReportStage::Data && srcBuf != dstBuf) {
        identity << (srcBuf == verifiedBuf ? "source" : "destination");
        if (verifiedBuf->getMPIRank() >= 0) identity << ", owner rank " << verifiedBuf->getMPIRank();
        else identity << ", " << verifiedBuf->getBufferString();
    } else {
        // The local read mask and write pattern have no independent source payload.
        identity << (srcBuf == dstBuf ? "generated: " : verifiedBuf == srcBuf ? "src: " : "dst: ")
                 << verifiedBuf->getBufferString();
    }
    identity << '\n';
}

// Write the mismatch dump; returns the file path, or an empty string on failure.
std::string writeDumpFile(const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                          const MemcpyBuffer* verifiedBuf, HGdeviceptr buffer, const VerifyScan& scan,
                          unsigned long long numElements, const char* patternName,
                          ReportStage stage = ReportStage::Data, const std::string& context = {},
                          const std::string& tag = {}) {
    std::ofstream f;
    const std::string path = openDumpFile(f, srcBuf, dstBuf, verifyLinkId(verifiedBuf), scan.first.offset, context, tag);
    if (!f.is_open()) {
        std::stringstream w;
        w << "data-verification dump: cannot create file '" << path << "'";
        RecordWarning(w);
        return "";
    }

    writeVerificationContext(f, "# ", stage, srcBuf, dstBuf, verifiedBuf);
    field(f, "# ", "buffer") << (void*)buffer << "\n";
    if (patternName != nullptr) {
        field(f, "# ", "pattern") << patternName << "\n";
    }
    writeFirstMismatch(f, "# ", scan.first);
    writeStats(f, "# ", scan, numElements);
    field(f, "# ", "shown below") << scan.listed.size() << " of " << scan.total << " bad values";
    if (scan.total > scan.listed.size()) {
        f << " (set SAILBW_DUMP_SIZE=ALL to list every one)";
    }
    f << "\n";
    writeDumpLegend(f, scan.attributable);

    if (scan.attributable) {
        f << "#             offset        expected          actual             xor     src_content"
          << "    source  transfer\n";
        for (const VerifyMismatch& m : scan.listed) {
            f << std::setw(20) << std::dec << m.offset
              << "      " << hex8(m.expected)
              << "      " << hex8(m.actual)
              << "      " << hex8(m.expected ^ m.actual)
              << "      " << hex8(m.srcValue)
              << "  " << std::setw(8) << srcVerdict(scan, m)
              << "  " << std::setw(8) << transferVerdict(scan, m)
              << "\n";
        }
    } else {
        f << "#             offset        expected          actual             xor\n";
        for (const VerifyMismatch& m : scan.listed) {
            f << std::setw(20) << std::dec << m.offset
              << "      " << hex8(m.expected)
              << "      " << hex8(m.actual)
              << "      " << hex8(m.expected ^ m.actual)
              << "\n";
        }
    }

    if (!finishDump(f)) {
        std::stringstream w;
        w << "data-verification dump: failed to write file '" << path << "'";
        RecordWarning(w);
        return "";
    }
    return path;
}

void writeMismatchRow(std::ostream& os, const VerifyMismatch& m) {
    os << m.offset << " " << hex8(m.expected) << " " << hex8(m.actual) << " "
       << hex8(m.expected ^ m.actual) << '\n';
}

const char* const kPhaseTransientNote = "device check failed; host re-read found no mismatch (may be transient)";

void writeFailureSummary(std::ostream& r, const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                         const MemcpyBuffer* verifiedBuf, HGdeviceptr buffer, const VerifyScan& scan,
                         unsigned long long numElements, ReportStage stage, const std::string& sampleContext,
                         const char* patternName) {
    const bool phased = stage != ReportStage::Data;
    switch (stage) {
        case ReportStage::Data: r << "Data verification FAILED\n"; break;
        case ReportStage::Preparation: r << "Preparation verification FAILED (copy not started)\n"; break;
        case ReportStage::Warmup: r << "Warmup verification FAILED (preparation passed, timed copy not started)\n"; break;
        case ReportStage::DestinationReset: r << "Destination reinitialization FAILED (timed copy not started)\n"; break;
        case ReportStage::PostCopy: r << "Post-copy verification FAILED (preparation passed)\n"; break;
    }
    writeIdentity(r, "  ", srcBuf, dstBuf, sampleContext);
    writeVerificationContext(r, "  ", stage, srcBuf, dstBuf, verifiedBuf);
    if (patternName != nullptr) {
        field(r, "  ", "pattern") << patternName << "\n";
    }
    if (scan.total == 0) {
        field(r, "  ", "note") << (phased ? kPhaseTransientNote :
            "the check found a mismatch but reading the buffer back showed none (may be transient)") << '\n';
    } else {
        if (!phased) {
            HGdeviceptr firstAddr = (HGdeviceptr)((char*)buffer + scan.first.offset * sizeof(unsigned int));
            field(r, "  ", "first bad address") << (void*)firstAddr << "\n";
        }
        writeFirstMismatch(r, "  ", scan.first);
        writeStats(r, "  ", scan, numElements);
    }
    const bool injectionPossible = phased ? stage == ReportStage::PostCopy && verifiedBuf == dstBuf
                                          : scan.total != 0 && (verifiedBuf == dstBuf || srcBuf->getMPIRank() < 0);
    if (injectionPossible && faultMatchesLink(verifyLinkId(srcBuf), verifyLinkId(dstBuf))) {
        field(r, "  ", "note") << "values corrupted by SAILBW_VERIFY (simulated fault)\n";
    }
}

void reportFailure(const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                   const MemcpyBuffer* verifiedBuf, HGdeviceptr buffer,
                   const unsigned int* hostPattern, const unsigned int* hostInitPattern,
                   unsigned long long numElements, unsigned int numPatternElements,
                   const char* patternName, bool compareSource) {
    const auto expectedWord = [&](uint64_t offset) { return hostPattern[offset % numPatternElements]; };
    const VerifyScan scan = scanVerifiedBuffer(srcBuf, verifiedBuf, buffer, expectedWord, hostInitPattern,
                                               numElements, numPatternElements, parseDumpSize(), compareSource);
    std::stringstream r;
    const auto stage = patternName && gSettings.verifyStages ? ReportStage::PostCopy : ReportStage::Data;
    writeFailureSummary(r, srcBuf, dstBuf, verifiedBuf, buffer, scan, numElements, stage, {}, patternName);
    if (scan.total == 0) {
        RecordError(r);
        return;
    }
    std::string path = writeDumpFile(srcBuf, dstBuf, verifiedBuf, buffer, scan,
                                     numElements, patternName, stage);
    if (!path.empty()) {
#ifdef MULTINODE
        field(r, "  ", "dumped file") << env->getHostname() << ":" << path
                                      << " (on the reporting rank's node)\n";
#else
        field(r, "  ", "dumped file") << path << "\n";
#endif
    }
    RecordError(r);
}

}  // namespace

const char* verificationStageName(ReportStage stage) {
    switch (stage) {
        case ReportStage::Data: return "post-copy only (preparation not checked)";
        case ReportStage::Preparation: return "preparation";
        case ReportStage::Warmup: return "warmup";
        case ReportStage::DestinationReset: return "destination reinitialization";
        case ReportStage::PostCopy: return "post-copy";
    }
    return "unknown";
}

int verifyLinkId(const MemcpyBuffer* buf) {
    int rank = buf->getMPIRank();
    return rank >= 0 ? rank : buf->getBufferIdx();
}

static std::string formatCheckpoint(const MemcpyBuffer* src, const MemcpyBuffer* dst,
                                    const MemcpyBuffer* checked, const VerifyScan& scan,
                                    size_t words, ReportStage stage, unsigned int sample, size_t transport) {
    const HGdeviceptr buffer = checked->getBuffer();
    const std::string context = "sample " + std::to_string(sample) + ", transport " + std::to_string(transport);
    std::stringstream report;
    writeFailureSummary(report, src, dst, checked, buffer, scan, words, stage, context, nullptr);
    if (scan.total) {
        const std::string tag = "_pid" + std::to_string(getpid()) + "_sample" + std::to_string(sample) +
                                "_transport" + std::to_string(transport) + (checked == src ? "_source" : "_destination");
        const auto path = writeDumpFile(src, dst, checked, buffer, scan, words, nullptr, stage, context, tag);
        field(report, "  ", "dumped file") << (path.empty() ? "unavailable" : env->getHostname() + ":" + path) << '\n';
    }
    return report.str();
}

std::string verifyStageMismatch(const MemcpyBuffer* src, const MemcpyBuffer* dst,
                                const MemcpyBuffer* checked, const unsigned int* pattern,
                                size_t words, unsigned int patternWords, ReportStage stage,
                                unsigned int sample, size_t transport) {
    const auto expected = [&](uint64_t offset) { return pattern[offset % patternWords]; };
    const auto scan = scanVerifiedBuffer(src, checked, checked->getBuffer(), expected, nullptr,
                                         words, patternWords, parseDumpSize(), false);
    return formatCheckpoint(src, dst, checked, scan, words, stage, sample, transport);
}

std::string checkLocalReadInput(const MemcpyBuffer* src, const MemcpyBuffer* dst,
                                size_t words, ReportStage stage, unsigned int sample, size_t transport) {
    // The input is indexed by uint4, not a repeating copy pattern. Do not
    // interpret the four-byte placeholder destination as a payload.
    const auto expected = [](uint64_t word) {
        constexpr unsigned int add[] = {0, 0x12345678u, 0xABCDEF01u, 0xDEADBEEFu};
        return static_cast<unsigned int>(word / 4) + add[word % 4];
    };
    const auto scan = scanVerifiedBuffer(src, src, src->getBuffer(), expected, nullptr,
                                         words, 0, parseDumpSize(), false);
    if (scan.total == 0) return {};
    return formatCheckpoint(src, dst, src, scan, words, stage, sample, transport);
}

std::string validateVerificationSpec() {
    return verificationSpec().error;
}

void verifyInjectFaultIfRequested(HGdeviceptr buffer, unsigned long long size, int linkSrcId,
                                  int linkDstId, const std::shared_ptr<NodeHelper>& nodeHelper, bool hostBuffer) {
    if (!faultMatchesLink(linkSrcId, linkDstId)) {
        return;
    }
    // A valid payload cannot contain eight consecutive zero words at its head.
    unsigned int anomalies[8] = {0};
    size_t corruptBytes = static_cast<size_t>(std::min<unsigned long long>(sizeof(anomalies), size));
    if (hostBuffer) {
        std::memset(reinterpret_cast<void*>(buffer), 0, corruptBytes);
        return;
    }
    HG_ASSERT(hgMemcpyAsync(buffer, (HGdeviceptr)anomalies, corruptBytes, HG_STREAM_PER_THREAD));
    HG_ASSERT(nodeHelper->streamSynchronizeWrapper(HG_STREAM_PER_THREAD));
}

void verifyReportFailure(const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                         const MemcpyBuffer* verifiedBuf, const unsigned int* hostPattern,
                         const unsigned int* hostInitPattern, unsigned long long numElements,
                         unsigned int numPatternElements) {
    // Split-warp copies overwrite parts of both buffers, so neither is an
    // independent source snapshot. Only ordinary copies supply a prefill pattern.
    reportFailure(srcBuf, dstBuf, verifiedBuf, verifiedBuf->getBuffer(), hostPattern,
                  hostInitPattern, numElements, numPatternElements, nullptr, hostInitPattern != nullptr);
}

void verifyReportPatternFailure(const MemcpyBuffer* owner, HGdeviceptr buffer,
                                const unsigned int* hostPattern, unsigned long long numElements,
                                unsigned int numPatternElements, const char* patternName) {
    // Generated verification values have no independent source payload to compare.
    reportFailure(owner, owner, owner, buffer, hostPattern, nullptr,
                  numElements, numPatternElements, patternName, false);
}

#ifdef MULTINODE
std::string dumpAndFormatPairMismatch(const MemcpyBuffer* srcBuf, const MemcpyBuffer* dstBuf,
                                const MemcpyBuffer* verifiedBuf, uint32_t seed, size_t bytes,
                                const std::string& sampleContext, const std::string& dumpTag,
                                unsigned long long logicalWordBase, ReportStage stage) {
    const size_t numElements = bytes / sizeof(uint32_t);
    const auto expectedWord = [seed](uint64_t offset) { return pairPatternWord(seed, offset); };
    ASSERT(stage != ReportStage::Data);
    HGdeviceptr buffer = verifiedBuf->getBuffer();
    const unsigned long long listLimit = parseDumpSize();
    std::ofstream file;
    const std::string path = openDumpFile(file, srcBuf, dstBuf, verifyLinkId(verifiedBuf), 0, sampleContext, dumpTag);
    writeVerificationContext(file, "# ", stage, srcBuf, dstBuf, verifiedBuf);
    field(file, "# ", "logical word base") << logicalWordBase << '\n';
    unsigned long long written = 0;
    const auto scan = scanVerifiedBuffer(srcBuf, verifiedBuf, buffer, expectedWord, nullptr,
                                         numElements, 0, std::min(listLimit, kDefaultDumpSize), false,
        [&](const VerifyMismatch &m) {
            if (written < listLimit) {
                if (written == 0) {
                    writeFirstMismatch(file, "# ", m);
                    file << "# offset(word) expected actual xor\n";
                }
                writeMismatchRow(file, m);
                written++;
            }
        });
    if (scan.total == 0) {
        field(file, "# ", "note") << kPhaseTransientNote << '\n';
    } else {
        writeStats(file, "# ", scan, numElements);
        field(file, "# ", "shown above") << written << " of " << scan.total << " bad values\n";
    }
    const bool dumpOk = finishDump(file);
    std::ostringstream report;
    writeFailureSummary(report, srcBuf, dstBuf, verifiedBuf, buffer, scan, numElements,
                        stage, sampleContext, nullptr);
    if (scan.total != 0) {
        field(report, "  ", "first bad logical offset") << logicalWordBase + scan.first.offset << " (word)\n";
    }
    field(report, "  ", "dumped file") << env->getHostname() << ":" << path
                                       << (dumpOk ? "\n" : scan.total == 0 ? " (FAILED to create or write)\n"
                                                                           : " (FAILED to create or write; mismatch details follow)\n");
    if (scan.total != 0) {
        report << "  offset(word) expected actual xor\n";
        for (const auto &m : scan.listed) {
            writeMismatchRow(report << "  ", m);
        }
        field(report, "  ", "shown in log") << scan.listed.size() << " of " << scan.total << " bad values\n";
    }
    return report.str();
}

#endif  // MULTINODE
