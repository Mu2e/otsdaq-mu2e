#include "dtcInterfaceLib/EVBErrorStatus.h"
#include "otsdaq-mu2e/FEInterfaces/DTCFrontEndInterface.h"
#include "otsdaq-mu2e/FEInterfaces/ROCPolarFireCoreInterface.h"  // actionLock_ for ProgramROCsSafe
#include "otsdaq-mu2e/FEInterfaces/RocFlashProgrammer.h"
#include "otsdaq/FECore/FEVInterfacesManager.h"
#include "otsdaq/FECore/MakeInterface.h"
#include "otsdaq/Macros/BinaryStringMacros.h"
// #include "otsdaq/Macros/InterfacePluginMacros.h"

// #include <fstream>

// ROOT includes
#include "TFile.h"
#include "TGraph.h"
#include "TH1.h"

#include <dirent.h>
#include <sys/stat.h>
#include <iomanip>
#include <mutex>
#include <thread>

using namespace ots;

#undef __MF_SUBJECT__
#define __MF_SUBJECT__ "DTCFrontEndInterface"

#undef LOCAL_COUT_HDR
#define LOCAL_COUT_HDR                                                              \
	(threadStruct->thisDTC_                                                         \
	     ? ("FE:"                                                                   \
	        "DTCFrontEndInterface" +                                                \
	        std::string(":") + threadStruct->thisDTC_->getDeviceUID() + ":dev" +    \
	        std::to_string(threadStruct->thisDTC_->GetDevice()->getDeviceIndex()) + \
	        "\t<> ")                                                                \
	     : "")

namespace
{
/// Name of the extra output argument appended to every "ROC FEMacro - X" wrapper,
/// reporting which ROC links succeeded/failed when the macro runs on many ROCs.
const char* const ROC_LINK_SUMMARY_ARG = "Link Summary";

uint32_t readEVBBufferTestStatus(DTCLib::DTC* dtc)
{
	if(!dtc)
		throw std::runtime_error("Cannot check EVB 0x9370: DTC is not initialized");
	try
	{
		return dtc->ReadEventBuilderErrorFlagsRaw();
	}
	catch(const std::exception& readError)
	{
		throw std::runtime_error("DTC " + dtc->getDeviceUID() +
		                         ": cannot check EVB 0x9370; " + readError.what());
	}
}

// Sticky 0x9370 bits that are known checker/build defects on specific bitfiles and must
// NOT count against run validity or block the start gate.  The bits stay visible in EVB
// Status and every run report; only the pass/fail decision ignores them.
//
// Bit 13 (RX_FCS_BAD): sets on the receiver as soon as the peer's idle frames arrive, on
// every build since 2026-09-17.  hw agent 2026-09-21: the CHECKER is wrong, not the sender
// -- the 09-18 ILA capture recomputed the failing idle frame's FCS two ways and it matched
// the wire; checker RTL unchanged across builds, so the fault is in how it is built (probe
// rxCRCword/rxCRCen in evb_rx_ila).  Per-build list is the agreed holding pattern for the
// builds below.  Every build through 0xd60924a0 (Sep-24 20:00) has been ruled known-false
// by the hw agent; on 0xd60924a0 the new bits[31:27] bit-13 event counter saturates at 31
// during clean data (wire counts exact), which is what proved the checker was still wrong.
// hw agent 2026-09-25: THE BUILD AFTER 0xd60924a0 is the first where bit 13 AND the counter
// must read 0 every run -- do not exclude it.  For a one-off on the bench, use the
// "Ignore 0x9370 bits at start" macro input instead of editing this list.
// This is the single source of truth -- the start gate and the buffer-test run-validity
// check both call it, so the two can no longer drift apart (they did on 2026-09-22).
uint32_t evbKnownDefectMask(DTCLib::DTC* dtc)
{
	if(!dtc)
		return 0;
	uint32_t designDate = 0;
	try
	{
		designDate = dtc->ReadDesignDateRaw();
	}
	catch(...)
	{
		designDate = 0;  //a failed read counts as an unknown build, as before
	}
	switch(designDate)
	{
	case 0xd6091797:  // Sep-17
	case 0xd60919a0:  // Sep-19
	case 0xd6092192:  // Sep-21
	case 0xd6092291:  // Sep-22 11:00 (last build with the known checker fault, per hw agent)
	case 0xd6092496:  // Sep-24 16:00 (bit 13 still sets at first poll; user decision 2026-09-24)
	case 0xd60924a0:  // Sep-24 20:00 (first checker fix + bits 31:27 counter; counter saturates
		//  at 31 during clean data -> checker still firing; hw agent 2026-09-25:
		//  "known-false, exclude"; THE BUILD AFTER THIS must read bit 13 = 0)
		return (1u << 13);
	default:
		return 0;
	}
}

// Retransmission (link re-sends lost frames) is in the bitfile from 0xd6100291 (Oct-02 11:00,
// first one on the bench).  On those builds bit 1 (RX_SEQ_GAP) alone is a recovered loss, not
// a bad run; the run is bad only if a resend never lands (bit 27 or an RX_ACKPOS resend_req
// still set after traffic stops).  0x9004 bit 7 is the 6-ROC flag, so compare without it.
bool evbHasRetransmission(DTCLib::DTC* dtc)
{
	if(!dtc)
		return false;
	constexpr uint32_t sixRocFlag               = 0x80u;
	constexpr uint32_t firstRetransmissionBuild = 0xd6100291u;
	uint32_t           designDate               = 0;
	try
	{
		designDate = dtc->ReadDesignDateRaw();
	}
	catch(...)
	{
		designDate = 0;  //a failed read counts as an unknown build, as before
	}
	return (designDate & ~sixRocFlag) >= (firstRetransmissionBuild & ~sixRocFlag);
}

// Bit 12 (RX_FRAME_SIZE): from 0xd6110998 (Nov-09 18:00) a frame that arrives cut is dropped
// at its end and the sender re-sends it; 0x9264 counts them.  hw agent 2026-11-10: bit 12
// with complete data is normal on that bitfile, never FAIL (run15/16/17 at N=8: bit 12 on
// 5-7 of 8 DTCs, 100000 subevents and 12500 events on all).  On older builds bit 12 came with
// split records, so there it still invalidates the run.  Compared as the 0x9264 layout is:
// low 28 bits of 0x9004 (the top nibble is the flavor), without the 6-ROC flag.
// Bit 13 (RX_FCS_BAD), hw agent 2026-11-19: a frame with a bad checksum is thrown away and
// re-sent the same way, so it is excused on the same bitfiles (it marks a marginal link).
bool evbResendsCutFrames(DTCLib::DTC* dtc)
{
	if(!dtc)
		return false;
	constexpr uint32_t comparableBits           = 0x0FFFFF7Fu;
	constexpr uint32_t firstCutFrameResendBuild = 0xd6110998u;
	uint32_t           designDate               = 0;
	try
	{
		designDate = dtc->ReadDesignDateRaw();
	}
	catch(...)
	{
		designDate = 0;  //a failed read counts as an unknown build, as before
	}
	return (designDate & comparableBits) >= (firstCutFrameResendBuild & comparableBits);
}

uint32_t evbRecoveredLossMask(DTCLib::DTC* dtc)
{
	uint32_t recoveredLossMask = 0;
	if(evbHasRetransmission(dtc))
		recoveredLossMask |= DTCLib::EVBRxSequenceGapBit;
	if(evbResendsCutFrames(dtc))
		recoveredLossMask |= DTCLib::EVBRxFrameSizeBit | DTCLib::EVBRxFCSBadBit;
	return recoveredLossMask;
}

// 0x9174 (one read; the two halves count on different clocks, so a read on a busy link can
// be off by one -- quiet-run values are exact) and the RX_ACKPOS row of every peer.
// peersRequestingResend = peers whose last header still asked us to resend.
std::string formatEVBRetransmission(DTCLib::DTC*       dtc,
                                    const std::string& indent,
                                    unsigned&          peersRequestingResend)
{
	std::ostringstream o;
	peersRequestingResend = 0;
	try
	{
		const uint32_t resendCount = dtc->ReadEVBResendCountRaw();
		o << indent << "Resends requested by this RX (0x9174[15:0]): "
		  << dtc->ReadEVBResendsRequested(resendCount) << "\n"
		  << indent << "Resends served by this TX (0x9174[31:16]):   "
		  << dtc->ReadEVBResendsServed(resendCount) << "\n";
	}
	catch(const std::exception& readError)
	{
		o << indent << "0x9174 read error " << readError.what() << "\n";
	}

	const uint8_t startNode = dtc->ReadEVBStartNode();
	const uint8_t numNodes =
	    std::min<uint8_t>(dtc->ReadEVBNumberOfDestinationNodes(), 32);
	const int selfSlot = static_cast<int>(dtc->ReadEVBLocalMACAddress()) - startNode;
	o << indent << "Peer feedback on our stream (RX_ACKPOS row 0xA, snapshot):\n";
	for(uint8_t slot = 0; slot < numNodes; ++slot)
	{
		if(slot == selfSlot)
			continue;
		const auto ackPosition = DTCLib::DecodeEVBAckPosition(
		    dtc->ReadEVBStats(DTCLib::DTC_EVBStatsType_RxAckPosition, slot));
		if(ackPosition.resendRequested)
			++peersRequestingResend;
		o << indent << "  from #" << static_cast<int>(startNode + slot)
		  << ": resend_req=" << ackPosition.resendRequested << "  last_seq_seen=0x"
		  << std::hex << std::setw(2) << std::setfill('0')
		  << static_cast<int>(ackPosition.lastSequenceSeen) << std::dec
		  << std::setfill(' ') << "  ack_pos=" << ackPosition.ackPosition
		  << (ackPosition.resendRequested ? "  <- peer still waiting for a resend" : "")
		  << "\n";
	}
	return o.str();
}

void snapshotEVBStallCounters(DTCLib::DTC*                           dtc,
                              std::array<std::atomic<uint32_t>, 15>& target,
                              std::atomic<bool>&                     valid)
{
	const auto values = dtc->ReadEVBStallCounters();
	for(size_t index = 0; index < target.size() && index < values.size(); ++index)
		target[index] = values[index];
	valid = true;
}

// "Check ROC Emulator Data" for the buffer test: the DTC's ROC emulator fills each block with
// 16-bit pairs [constant, counter]; the counter steps by 2 per pair and runs on from one block
// to the next on the same source DTC and link (bench dumps 2026-10-02..07, e.g. 0x1a31/0x4201,
// 0x4203, ...).  Checks: equal packet count on every non-empty block, the constant unchanged
// inside a block, the counter stepping by 2, and the block starting where the previous one on
// that source/link ended.  The first mismatch throws: the detached thread exits at once with the
// bad block in the error message (user 2026-10-07: any failure stops the test immediately).
void checkROCEmulatorBlock(
    DTCFrontEndInterface::DetachedBufferTestThreadStruct& threadStruct,
    DTCLib::DTC_DataHeaderPacket&                         dataHeader,
    const DTCLib::DTC_DataBlock&                          dataBlock,
    uint8_t                                               sourceDTCId,
    uint64_t                                              eventWindowTag)
{
	const unsigned link = static_cast<unsigned>(dataHeader.GetLinkID());
	if(link >= 6)
		return;
	const int payloadBytes = static_cast<int>(dataHeader.GetByteCount()) - 16;
	if(payloadBytes <= 0 || ((dataHeader.GetStatus() >> 3) & 1))
		return;  // header-only or timed-out block: nothing to check

	auto hex4 = [](uint16_t value) {
		std::ostringstream o;
		o << "0x" << std::hex << std::setw(4) << std::setfill('0') << value;
		return o.str();
	};
	auto noteError = [&](std::vector<uint64_t>& counter, const std::string& what) {
		++counter[link];
		std::ostringstream o;
		o << "ROC emulator data check FAILED at EWT " << eventWindowTag << " src 0x"
		  << std::hex << int(sourceDTCId) << std::dec << " link " << link << ": " << what
		  << "\n";
		o << "  Data header: " << dataHeader.toJSON() << "\n";
		o << "  Payload (" << payloadBytes << " bytes, 16-bit words, first 64):";
		const uint16_t* payloadWords =
		    reinterpret_cast<const uint16_t*>(dataBlock.GetData());
		const size_t wordsToShow =
		    std::min<size_t>(64, static_cast<size_t>(payloadBytes) / 2);
		for(size_t wordIndex = 0; wordIndex < wordsToShow; ++wordIndex)
			o << (wordIndex % 8 == 0 ? "\n    " : " ") << std::hex << std::setw(4)
			  << std::setfill('0') << payloadWords[wordIndex];
		o << std::dec << std::setfill(' ')
		  << "\n  Stopping the buffer test (Check ROC Emulator Data is on).";
		threadStruct.rocEmulatorFirstErrors_.push_back(o.str());
		throw std::runtime_error(o.str());
	};

	const int packets = payloadBytes / 16;
	if(threadStruct.rocEmulatorExpectedPackets_ < 0)
		threadStruct.rocEmulatorExpectedPackets_ = packets;
	else if(packets != threadStruct.rocEmulatorExpectedPackets_)
		noteError(threadStruct.rocEmulatorPacketCountErrorsCount_,
		          "packet count " + std::to_string(packets) +
		              " != " + std::to_string(threadStruct.rocEmulatorExpectedPackets_) +
		              " seen first");

	const uint16_t* words     = reinterpret_cast<const uint16_t*>(dataBlock.GetData());
	const size_t    wordCount = static_cast<size_t>(payloadBytes) / 2;
	if(wordCount < 2)
		return;
	const uint16_t streamKey = static_cast<uint16_t>((uint16_t(sourceDTCId) << 3) | link);
	const uint16_t constantWord    = words[0];
	uint16_t       expectedCounter = words[1];
	auto           previous        = threadStruct.rocEmulatorNextCounter_.find(streamKey);
	if(previous != threadStruct.rocEmulatorNextCounter_.end() &&
	   words[1] != previous->second)
		noteError(
		    threadStruct.rocEmulatorDataErrorsCount_,
		    "block starts at counter " + hex4(words[1]) + ", expected " +
		        hex4(previous->second) + " after the previous block (" +
		        std::to_string(static_cast<uint16_t>(words[1] - previous->second) / 2) +
		        " pairs skipped)");
	for(size_t index = 0; index + 1 < wordCount; index += 2)
	{
		if(words[index] != constantWord)
		{
			noteError(threadStruct.rocEmulatorDataErrorsCount_,
			          "pair " + std::to_string(index / 2) + " constant " +
			              hex4(words[index]) + " != " + hex4(constantWord));
			break;
		}
		if(words[index + 1] != expectedCounter)
		{
			noteError(threadStruct.rocEmulatorDataErrorsCount_,
			          "pair " + std::to_string(index / 2) + " counter " +
			              hex4(words[index + 1]) + " != expected " +
			              hex4(expectedCounter));
			break;
		}
		expectedCounter = static_cast<uint16_t>(expectedCounter + 2);
	}
	threadStruct.rocEmulatorNextCounter_[streamKey] =
	    static_cast<uint16_t>(words[wordCount - 1] + 2);
}

// Sum (now - last snapshot) into the run totals, wrap-safe in 32 bits, then advance the snapshot.
// Element 13 (EVBOutputLongestHold) is a since-reset maximum, not a counter: track the highest
// value seen across snapshots rather than accumulating meaningless deltas.
void accumulateEVBStallCounters(DTCLib::DTC*                           dtc,
                                std::array<std::atomic<uint32_t>, 15>& lastSnapshot,
                                std::array<std::atomic<uint64_t>, 15>& accumulated)
{
	static const size_t longestHoldIndex = 13;
	const auto          values           = dtc->ReadEVBStallCounters();
	for(size_t index = 0; index < lastSnapshot.size() && index < values.size(); ++index)
	{
		if(index == longestHoldIndex)
		{
			if(values[index] > accumulated[index])
				accumulated[index] = values[index];
		}
		else
			accumulated[index] +=
			    static_cast<uint32_t>(values[index] - lastSnapshot[index]);
		lastSnapshot[index] = values[index];
	}
}

std::string requireEVBBufferTestReady(DTCLib::DTC* dtc, uint32_t operatorIgnoreMask = 0)
{
	// SoftReset drops bit 25 (DDR calibration done) for ~1 s through the reset chain;
	// wait it out, but refuse immediately on any sticky error
	// Bit 1 (RX sequence gap) on a retransmission build means a lost frame was re-sent and
	// recovered; the running thread already treats it as informational, and at N=8 a peer's
	// emulator can start first and lose a frame to this DTC before this DTC's own start
	// gate runs (seen 2026-10-26 14:20, Trk01_DTC1 refused with 0x06000002).  Apply the same
	// recovered-loss mask here so the gate agrees with the run-time check.  The same holds
	// for bit 12 (frame arrived cut, dropped at its end and re-sent) from 0xd6110998.
	const uint32_t knownDefectMask = evbKnownDefectMask(dtc);
	const uint32_t buildMask       = knownDefectMask | evbRecoveredLossMask(dtc);
	const uint32_t ignoreMask =
	    buildMask | (operatorIgnoreMask & DTCLib::EVBDefinedErrorMask);

	const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
	uint32_t   value    = readEVBBufferTestStatus(dtc);
	uint32_t   masked   = value & ~ignoreMask;
	auto       check    = DTCLib::CheckEVBStatus(masked);
	int        waitedMs = 0;
	while(!check.ddrCalibrated && check.stickyErrors == 0 &&
	      std::chrono::steady_clock::now() < deadline)
	{
		std::this_thread::sleep_for(std::chrono::milliseconds(100));
		waitedMs += 100;
		value  = readEVBBufferTestStatus(dtc);
		masked = value & ~ignoreMask;
		check  = DTCLib::CheckEVBStatus(masked);
	}
	std::string report = DTCLib::FormatEVBStatusCheck(
	    value, dtc->getDeviceUID(), false, true, true, ignoreMask);
	if(knownDefectMask)
		report +=
		    "NOTE: bit 13 (RX_FCS_BAD) excluded from start gate on this bitfile (checker "
		    "defect, not data loss); still reported in EVB Status.\n";
	if(operatorIgnoreMask & DTCLib::EVBDefinedErrorMask)
	{
		std::ostringstream m;
		m << "NOTE: operator override: 0x9370 bits 0x" << std::hex
		  << (operatorIgnoreMask & DTCLib::EVBDefinedErrorMask) << std::dec
		  << " excluded from the start gate this session (FE Macro 'EVB Start-Gate "
		     "Ignore "
		     "Mask'); still reported in EVB Status.\n";
		report += m.str();
	}
	if(waitedMs)
		report += "Waited " + std::to_string(waitedMs) +
		          " ms for DDR calibration (bit 25) after reset.\n";
	if(!check.readyToStart())
		throw std::runtime_error("Hardware EVB buffer test cannot start.\n" + report);
	return report +
	       "Before the first event, SoftReset all participating DTCs together with "
	       "traffic stopped. This check does not reset hardware.\n";
}

// ---- EVB link 7 (10GbE) reset and lock, per doc/EVB3/EVB3_link7_reset_software_handoff.md ----
// 0x9118 bit 7 is a LEVEL that restarts the link-7 TX/RX start-up sequencers (0x9138 bits
// 15/31); the GT reset-done bits and PLL stay up.  SoftReset zeroes 0x9118 (bench-verified
// 2026-09-24), but software still clears it explicitly.  Bits 6:0 are live ROC-link resets,
// so every write is read-modify-write (DTC_Registers::SetEVBLinkSERDESReset).
// Registers are read through named mu2e-pcie-utils functions (DTC_Registers::Read...Raw).
constexpr uint32_t kLink7ResetDoneMask = 0x80808080;  // 0x9138 bits 7, 15, 23, 31
constexpr uint32_t kLink7Bit           = 1u << 7;

// 0x9268 (EVB TX rewind diag) decoded for the buffer-test log: the hw agent wants it at the
// first poll after the emulators start and again at the end of the run, on every DTC.
std::string formatEVBTxRewindDiag(DTCLib::DTC* dtc)
{
	std::stringstream formatted;
	try
	{
		const uint32_t txRewindDiag = dtc->ReadEVBTxRewindDiagRaw();
		// Layout from bitfile 0xd6110594 on (hw agent 2026-11-05): [31:16] drift at the last
		// position mismatch (bit 15 set = last-word check, clear = header check; [14:0] side-band
		// index minus expected, two's complement: +n = n words skipped, -n = n words repeated),
		// [15:8] mismatch count, [7:0] ring refusals.
		// hw agent 2026-11-06: [31:16] = 15-bit two's complement staging head minus expected position
		// (negative = behind / repeated, positive = ahead / skipped), bit 15 = last-word check.
		const uint32_t driftField = (txRewindDiag >> 16) & 0xFFFF;
		int            driftWords = static_cast<int>(driftField & 0x7FFF);
		if(driftWords & 0x4000)
			driftWords -= 0x8000;
		formatted << "0x9268 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << txRewindDiag << std::dec << std::setfill(' ') << " (drift "
		          << driftWords << " words " << (driftWords < 0 ? "behind" : "ahead")
		          << " at " << ((driftField & 0x8000) ? "last-word" : "header")
		          << " check, mismatches " << ((txRewindDiag >> 8) & 0xFF)
		          << ", acks/rewinds refused " << (txRewindDiag & 0xFF) << ")";
		const uint32_t slotHealth = dtc->ReadEVBSlotHealthRaw();
		formatted << "; 0x9260 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << slotHealth << std::dec << std::setfill(' ') << " (sticky "
		          << ((slotHealth >> 31) & 1) << ", stale-inventory events [30:16] = "
		          << ((slotHealth >> 16) & 0x7FFF)
		          << ", slot turn-overs that re-read [15:8] = "
		          << ((slotHealth >> 8) & 0xFF)
		          << ", slot clears [7:0] = " << (slotHealth & 0xFF) << ")";
		// 0x926C EVB_PATTERN_WATCH and 0x9270 EVB_RX_POS_GAP (hw agent 2026-11-05, both SoftReset-cleared)
		const uint32_t patternWatch = dtc->ReadEVBPatternWatchRaw();
		formatted << "; 0x926C = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << patternWatch << std::dec << std::setfill(' ')
		          << " (non-consecutive words: write " << ((patternWatch >> 24) & 0xFF)
		          << " / read " << ((patternWatch >> 16) & 0xFF) << " / wire "
		          << ((patternWatch >> 8) & 0xFF) << " / dest "
		          << ((patternWatch >> 3) & 0x1F) << ", sticky write "
		          << ((patternWatch >> 2) & 1) << " read " << ((patternWatch >> 1) & 1)
		          << " wire " << (patternWatch & 1) << ")";
		const uint32_t rxPosGap = dtc->ReadEVBRxPosGapRaw();
		formatted << "; 0x9270 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << rxPosGap << std::dec << std::setfill(' ')
		          << " (data frames refused ahead of position [31:16] = "
		          << ((rxPosGap >> 16) & 0xFFFF)
		          << ", idle frames ahead asking resend [15:0] = " << (rxPosGap & 0xFFFF)
		          << ")";
		// 0x9274 (0xd61105a3, hw agent 2026-11-06): repeated frames refused by the receiver
		const uint32_t rxRepeatRefusal = dtc->ReadEVBRxRepeatRefusalRaw();
		formatted << "; 0x9274 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << rxRepeatRefusal << std::dec << std::setfill(' ')
		          << " (data frames refused as repeats [31:16] = "
		          << ((rxRepeatRefusal >> 16) & 0xFFFF)
		          << ", sequence gaps in order [15:8] = "
		          << ((rxRepeatRefusal >> 8) & 0xFF)
		          << ", sender restarts [7:0] = " << (rxRepeatRefusal & 0xFF) << ")";
		// 0x9264 and 0x9174 so the one line carries every register the hw agent asks for
		const uint32_t rxBadEnd    = dtc->ReadEVBRxBadEndRaw();
		const uint32_t resendCount = dtc->ReadEVBResendCountRaw();
		// hw agent 2026-11-09: the layout of 0x9264 depends on the bitfile of this DTC
		const uint32_t designDate = dtc->ReadDesignDateRaw();
		formatted << "; 0x9264 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << rxBadEnd << std::dec << std::setfill(' ') << " ("
		          << DTCLib::DTC_Registers::FormatEVBRxBadEndText(
		                 DTCLib::DTC_Registers::DecodeEVBRxBadEnd(rxBadEnd, designDate))
		          << ")"
		          << "; 0x9174 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << resendCount << std::dec << std::setfill(' ') << " (served "
		          << ((resendCount >> 16) & 0xFFFF) << ", requested "
		          << (resendCount & 0xFFFF) << ")";
		// hw agent 2026-11-10: 0x9100 (bit 9 = punched clock enable to the RJ-45 chain) and
		// 0x9308 (jitter attenuator) as they are during the run; run17 had bit 9 clear after
		// a configure by another ots instance and ran 2.5 % slower
		const uint32_t dtcControl       = dtc->ReadControlRaw();
		const uint32_t jitterAttenuator = dtc->ReadJitterAttenuatorCSRRaw();
		formatted << "; 0x9100 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << dtcControl << std::dec << std::setfill(' ')
		          << " (punched clock enable bit 9 = " << ((dtcControl >> 9) & 1u) << ")"
		          << "; 0x9308 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		          << jitterAttenuator << std::dec << std::setfill(' ');
	}
	catch(const std::exception& exception)
	{
		formatted << "0x9268/0x9260/0x926C/0x9270/0x9274/0x9264/0x9174/0x9100/0x9308 "
		             "read failed: "
		          << exception.what();
	}
	return formatted.str();
}

bool evbLink7TransceiverReady(uint32_t resetDone, uint32_t pllLocked)
{
	return (resetDone & kLink7ResetDoneMask) == kLink7ResetDoneMask &&
	       (pllLocked & kLink7Bit);
}

// One line per register, hex, with the link-7 bits decoded; this is what firmware asks for
// when a build refuses to lock.
std::string dumpEVBLink7Registers(DTCLib::DTC* dtc, const std::string& label)
{
	std::ostringstream o;
	o << "  [" << label << "] " << dtc->getDeviceUID() << ":\n";
	// addr is the named register (for the printout); readRegisterValue is its named mu2e-pcie-utils read
	auto line = [&](uint16_t           addr,
	                auto               readRegisterValue,
	                const char*        name,
	                const std::string& decode) {
		uint32_t v = 0;
		try
		{
			v = readRegisterValue();
		}
		catch(const std::exception& e)
		{
			o << "    0x" << std::hex << addr << std::dec << " " << name
			  << ": read error: " << e.what() << "\n";
			return;
		}
		o << "    0x" << std::hex << addr << " " << std::left << std::setw(20) << name
		  << std::right << " 0x" << std::setw(8) << std::setfill('0') << v << std::dec
		  << std::setfill(' ');
		if(!decode.empty())
		{
			std::string d   = decode;
			auto        sub = [&](const std::string& key, bool val) {
				size_t p = d.find(key);
				if(p != std::string::npos)
					d.replace(p, key.size(), val ? "1" : "0");
			};
			sub("$TXFSM", v & (1u << 15));
			sub("$RXFSM", v & (1u << 31));
			sub("$TX", v & (1u << 7));
			sub("$RX", v & (1u << 23));
			sub("$B7", v & kLink7Bit);
			sub("$B15", v & (1u << 15));
			sub("$B25", v & (1u << 25));
			o << "  " << d;
		}
		o << "\n";
	};
	line(
	    DTCLib::CFOandDTC_Register_DesignDate,
	    [&] { return dtc->ReadDesignDateRaw(); },
	    "design version",
	    "");
	line(
	    DTCLib::CFOandDTC_Register_SERDES_Reset,
	    [&] { return dtc->ReadSERDESResetRaw(); },
	    "SERDES reset",
	    "link-7 reset level=$B7");
	line(
	    DTCLib::CFOandDTC_Register_SERDES_ResetDone,
	    [&] { return dtc->ReadSERDESResetDoneRaw(); },
	    "SERDES reset done",
	    "link-7 TX done=$TX TX FSM=$TXFSM RX done=$RX RX FSM=$RXFSM");
	line(
	    DTCLib::CFOandDTC_Register_SERDES_PLLLocked,
	    [&] { return dtc->ReadSERDESPLLLockedRaw(); },
	    "SERDES PLL locked",
	    "link-7 PLL+clocks=$B7");
	line(
	    DTCLib::DTC_Register_SERDES_RXCDRLockStatus,
	    [&] { return dtc->ReadSERDESRXCDRLockStatusRaw(); },
	    "RX link locked",
	    "link-7 CDR LOCKED=$B7");
	line(
	    DTCLib::CFOandDTC_Register_SERDES_LoopbackEnable,
	    [&] { return dtc->ReadSERDESLoopbackEnableRaw(); },
	    "SERDES loopback",
	    "");
	line(
	    DTCLib::CFOandDTC_Register_FireFlyControlStatus,
	    [&] { return dtc->ReadFireflyCSRRaw(); },
	    "FireFly status",
	    "EVB FireFly present=$B25");
	line(
	    DTCLib::CFOandDTC_Register_LinkEnable,
	    [&] { return dtc->ReadLinkEnabledData(); },
	    "link enable",
	    "EVB TX=$B7 RX=$B15");
	line(
	    DTCLib::DTC_Register_EventBuilderErrorFlags,
	    [&] { return dtc->ReadEventBuilderErrorFlagsRaw(); },
	    "EVB error/status",
	    "");
	return o.str();
}

// Poll until pred() is true or timeoutMs elapses; returns the final pred() result.
template<typename Pred>
bool pollUntil(Pred pred, int timeoutMs, int stepUs = 500)
{
	const auto deadline =
	    std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
	while(!pred())
	{
		if(std::chrono::steady_clock::now() >= deadline)
			return pred();
		usleep(stepUs);
	}
	return true;
}
}  // namespace

// // some global variables, probably a bad idea. But temporary
// std::string RunDataFN = "";
// std::fstream runDataFile_;
// int FEWriteFile = 0;
// bool artdaqMode_ = true;

//=========================================================================================
DTCFrontEndInterface::DTCFrontEndInterface(
    const std::string&       interfaceUID,
    const ConfigurationTree& theXDAQContextConfigTree,
    const std::string&       interfaceConfigurationPath)
    : CFOandDTCCoreVInterface(
          interfaceUID, theXDAQContextConfigTree, interfaceConfigurationPath)
    , thisDTC_(0)
    , EmulatedCFO_(0)
{
	__FE_COUT__ << "instantiate DTC... " << getInterfaceUID() << " "
	            << theXDAQContextConfigTree << " " << interfaceConfigurationPath << __E__;

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__
		    << "Hardware Dev Mode identified, so forcing CFO emulation mode for DTC"
		    << __E__;
		emulate_cfo_ = true;
	}
	else
		emulate_cfo_ = getSelfNode().getNode("EmulateCFO").getValue<bool>();
	__FE_COUTV__(emulate_cfo_);

	try
	{
		enable_software_drp_ =
		    getSelfNode().getNode("EnableSoftwareDataRequestMode").getValue<bool>();
	}
	catch(...)
	{
		enable_software_drp_ = false;
	}  //ignore missing column, default to auto-gen DRP
	__FE_COUTV__(enable_software_drp_);

	DTCInstantiate();

}  // end constructor()

//==========================================================================================
DTCFrontEndInterface::~DTCFrontEndInterface(void)
{
	try
	{
		// Halt Detached Buffer Thread else if(command == "2" || command == "Halt")
		if(bufferTestThreadStruct_)
		{
			__FE_COUT__ << "Attempting to halt Buffer Test thread... " << __E__;

			// start mutex scope
			{
				std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
				bufferTestThreadStruct_->exitThread_ = true;
			}

			//check for thread to exit
			for(int i = 0; i < 10; ++i)
			{
				usleep(100 * 1000 /*100ms*/);  // sleep for exit time
				if(!bufferTestThreadStruct_->running_)
					break;
				__FE_COUT__ << "Waiting for thread to exit... #" << i << __E__;
			}

			if(bufferTestThreadStruct_->fp_)
			{
				__FE_COUT_WARN__ << "Buffer Test thread file was left open?! Closing..."
				                 << __E__;

				fclose(bufferTestThreadStruct_->fp_);
				bufferTestThreadStruct_->fp_ = nullptr;
			}

			__FE_COUT__ << "Detached Buffer Test thread exited. " << __E__;
			__FE_COUT__ << "Reading final status..." << __E__;
			__FE_COUT__ << DTCFrontEndInterface::getDetachedBufferTestStatus(
			    bufferTestThreadStruct_);
		}

		if(thisDTC_)
		{
			// uint32_t lossOfLockReadData = registerRead(0x93c8);	// read loss-of-lock counter
			__FE_COUTV__(thisDTC_->FormatRXCDRUnlockCountCFOLink());
		}

		// destroy ROCs before DTC destruction
		rocs_.clear();
	}
	catch(...)
	{
		__FE_COUT_WARN__ << "Exception caught on destruction." << __E__;
	}

	if(thisDTC_)
		delete thisDTC_;

	__FE_COUT__ << "Destructed." << __E__;
}  // end destructor()

//==============================================================================
void DTCFrontEndInterface::setParentPointers(CoreSupervisorBase*   supervisor,
                                             FEVInterfacesManager* manager)
{
	FEVInterface::setParentPointers(supervisor, manager);

	for(auto& roc : rocs_)
		roc.second->setParentPointers(supervisor, manager);
}  // end setParentPointers()

//==============================================================================
void DTCFrontEndInterface::registerFEMacros(void)
{
	__FE_COUT__ << "Registering DTC FE Macros... (inherited macro count = "
	            << mapOfFEMacroFunctions_.size() << ")" << __E__;

	registerFEMacroFunction(
	    "ROC Setup",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetupROCs),
	    std::vector<std::string>{
	        "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := "
	        "all)",
	        "Set Link RX/TX Enable (Default := false)",
	        "Set Link Timing Enable (Default := false)",
	        "Set ROC Emulation Enable (Default := false)",
	        "ROC Emulation Type (Default = 0: Internal, 1: Fiber-Loopback, 2: External)",
	        "ROC generated Data Payload fragment packet count (11-bits, Default := 16)",
	        "Block Null Heartbeats to ALL ROCs (Default := false)",
	        "Resequence Non-null Events for ALL ROCs (Default := false)",
	        "Set Auto-Gen DRP per ROC (Default := false)",
	        "Set ROC as DCS-only (Default := false)",
	    },
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Use this to control the parameters of the ROC Emulation of the DTC. "
	    "Internal ROC emulation does not require any fibers; the ROC is emulated without "
	    "using the link SERDES rx/tx. "
	    "Fiber-Loopback ROC emulation requires a single fiber connected between the link "
	    "SERDES rx <==> tx channels. "
	    "External ROC emulation uses the link SERDES rx/tx as though it is a ROC; this "
	    "means the rx/tx channels could be connected to another DTC, and the other DTC "
	    "would communicate to this emulated ROC following the ROC protocol of docdb-4914."
	    "\n\n"
	    "Note: Internal and External ROC emulation can co-exist on the same DTC link. "
	    "While Fiber-Loopback ROC emulation is exclusive to the other two types and will "
	    "take precedence."
	    "\n\n"
	    "Auto-Gen DRP per ROC: When enabled, the DTC generates Data Request Packets "
	    "automatically per-ROC (bits [21:16] of register 0x9114). The global "
	    "Autogenerate "
	    "DRP bit (register 0x9100 bit 23) is automatically cleared when per-ROC mode is "
	    "enabled, as the global override must be off for per-ROC control to take "
	    "effect."
	    "\n\n"
	    "Set ROC as DCS-only: the target ROC link(s) only carry DCS requests and replies "
	    "(bits [31:26] of register 0x9114, one bit per link). No heartbeats, event "
	    "window "
	    "markers or data requests are sent to that ROC, and the data readout does not "
	    "wait "
	    "for it, while the other ROCs of the DTC take data as before. Link RX/TX enable "
	    "is "
	    "set for a DCS-only link (needed for DCS), in the same register write as the "
	    "DCS-only bit, so the setting can be changed during a run without sending data "
	    "requests to that ROC. False clears DCS-only mode, after the link RX/TX enable "
	    "has "
	    "been set as requested.");

	registerFEMacroFunction(
	    "ROC Write",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::WriteROC),  // feMacroFunction
	    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
	                             "ROCs, or 0x111111 := all)",
	                             "address",
	                             "writeData"},
	    std::vector<std::string>{"Result"},  // namesOfOutput
	    1,                                   // requiredUserPermissions
	    "*",                                 // allowedCallingFEs
	    "This FE Macro writes data to a specific register on a specified link.");

	registerFEMacroFunction(
	    "ROC Read",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ReadROC),  // feMacroFunction
	    std::vector<std::string>{
	        "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := "
	        "all)",
	        "address",
	        "Fail on Exception (Default := true)"},  // namesOfInputArgs
	    std::vector<std::string>{"readData"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro reads data from a ROC given a link and address. "
	    "When 'Fail on Exception' is false, the links of ROCs that fail to read are "
	    "listed at the end of readData instead of aborting the macro.");

	registerFEMacroFunction(
	    "ROC Firmware Inventory",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ROCFirmwareInventory),
	    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
	                             "ROCs, or 0x111111 := all)"},
	    std::vector<std::string>{"Status", "InventoryJSON"},
	    1,
	    "*",
	    "This FE Macro reads firmware and board identity registers from selected ROCs "
	    "and returns a per-DTC inventory table. InventoryJSON contains a JSON array of "
	    "per-ROC objects for programmatic consumption.");

	registerFEMacroFunction(
	    "List Firmware Directory",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ListFirmwareDirectory),
	    std::vector<std::string>{"DirectoryPath"},
	    std::vector<std::string>{"DirectoryJSON"},
	    1,
	    "*",
	    "Lists subdirectories and files in a firmware directory path. "
	    "Returns JSON array of entries.");

	registerFEMacroFunction(
	    "ROC Block Read",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::BlockReadROC),
	    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
	                             "ROCs, or 0x111111 := all)",
	                             "address",
	                             "Number Of 16-bit words to Read (Default := 8)",
	                             "incrementAddress (Default := false)",
	                             "Fail on Exception (Default := true)"},
	    std::vector<std::string>{"readData"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro is used to read multiple words from a ROC. "
	    "When 'Fail on Exception' is false, the links of ROCs that fail to read are "
	    "listed at the end of readData instead of aborting the macro.");

	registerFEMacroFunction(
	    "ROC Block Write",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::BlockWriteROC),
	    std::vector<std::string>{
	        "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := "
	        "all)",
	        "address",
	        "writeData (CSV-literal or CSV-filename of 16-bit words, or keyword + "
	        "parameter 'AUTOGENERATE count')",
	        "incrementAddress (Default = false)",
	        "requestAck (Default = false)"},
	    std::vector<std::string>{"Status"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro enables users to write multiple words in the format of a comma "
	    "separated values or "
	    "a CSV file.");

	registerFEMacroFunction("Headers Format test",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::HeaderFormatTest),
	                        std::vector<std::string>{},
	                        std::vector<std::string>{"setRegister"},
	                        1,
	                        "*",
	                        "Use this FE Macro to test the header format using emulated "
	                        "CFO Heartbeat packets.");

	if(1)
	{
		registerFEMacroFunction(
		    "ROC_Write_ExtRegister",  // feMacroName
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::WriteExternalROCRegister),  // feMacroFunction
		    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
		                             "ROCs, or 0x111111 := all)",
		                             "block",
		                             "address",
		                             "writeData"},
		    std::vector<std::string>{"Result"},  // namesOfOutputArgs
		    1);                                  // requiredUserPermissions

		registerFEMacroFunction(
		    "ROC_Read_ExtRegister",
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::ReadExternalROCRegister),
		    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
		                             "ROCs, or 0x111111 := all)",
		                             "block",
		                             "address"},
		    std::vector<std::string>{"readData"},
		    1);  // requiredUserPermissions
	}

	// Until further subsystem ROC development starts up, ignore the external block register access of core ROC firmware template established for the ROC dev cards.
	if(0)  // unregistering of "temporarily" unused macros
	{
		registerFEMacroFunction(
		    "Buffer Test",
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::BufferTest),  // feMacroFunction
		    std::vector<std::string>{
		        "Data are SubEvents (Default: true)",
		        "Number of [Sub]Events (Default: 1)",
		        "Starting Event Window Tag (Default: 0)",
		        "Match Event Tags (Default: false)",
		        "Display Payload at GUI (Default: true)",
		        // "eventDuration (Default := 400)",
		        // "doNotReadBack (bool)",
		        "Save Binary Data to File (Default: false)"
		        // "Software Generated Data Requests (bool)",
		        // "Do Not Send Heartbeats (bool)"
		    },
		    std::vector<std::string>{"Result"},
		    1,  // requiredUserPermissions
		    "*",
		    "Read a specified number of events from the Data DMA channel-0, and attempt "
		    "to validate data."
		    // "Send a request for a number of events and waits for the respective responses. "
		    // "Currently, the responses are simulated data (a counter)."
		);

		registerFEMacroFunction(
		    "Pattern Test",
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::PatternTest),  // feMacroFunction
		    std::vector<std::string>{
		        "Data are SubEvents (Default: true)",
		        "Number of [Sub]Events (Default: 1)",
		        "Starting Event Window Tag (Default: 0)",
		        "Match Event Tags (Default: false)",
		        "Display Payload at GUI (Default: true)",
		        // "eventDuration (Default := 400)",
		        // "doNotReadBack (bool)",
		        "Save Binary Data to File (Default: false)"
		        // "Software Generated Data Requests (bool)",
		        // "Do Not Send Heartbeats (bool)"
		    },
		    std::vector<std::string>{"Result"},
		    1,  // requiredUserPermissions
		    "*",
		    "Read a specified number of events from the Data DMA channel-0, and attempt "
		    "to validate data."
		    // "Send a request for a number of events and waits for the respective responses. "
		    // "Currently, the responses are simulated data (a counter)."
		);

		registerFEMacroFunction(
		    "DTC_HighRate_DCS_Check",
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::DTCHighRateDCSCheck),
		    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
		                             "ROCs, or 0x111111 := all)",
		                             "loops",
		                             "baseAddress",
		                             "correctRegisterValue0",
		                             "correctRegisterValue1"},
		    std::vector<std::string>{},
		    1);  // requiredUserPermissions

		registerFEMacroFunction(
		    "DTC_HighRate_DCS_Block_Check",
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::DTCHighRateBlockCheck),
		    std::vector<std::string>{"Target ROC or Mask (Default = -1 := all configured "
		                             "ROCs, or 0x111111 := all)",
		                             "loops",
		                             "baseAddress",
		                             "correctRegisterValue0",
		                             "correctRegisterValue1"},
		    std::vector<std::string>{},
		    1);  // requiredUserPermissions

		registerFEMacroFunction(
		    "DTC_SendHeartbeatAndDataRequest",
		    static_cast<FEVInterface::frontEndMacroFunction_t>(
		        &DTCFrontEndInterface::DTCSendHeartbeatAndDataRequest),
		    std::vector<std::string>{
		        "numberOfRequests", "timestampStart", "useSWCFOEmulator", "rocMask"},
		    std::vector<std::string>{"readData"},
		    1);  // requiredUserPermissions

		registerFEMacroFunction("DTC Instantiate",
		                        static_cast<FEVInterface::frontEndMacroFunction_t>(
		                            &DTCFrontEndInterface::DTCInstantiate),
		                        std::vector<std::string>{},
		                        std::vector<std::string>{},
		                        1,  // requiredUserPermissions
		                        "*",
		                        "This FE Macro reinstantiates the DTC interface class.");

	}  // end unregistering of "temporarily" unused macros

	registerFEMacroFunction(
	    "Buffer Test Detached",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::BufferTest_detached),  // feMacroFunction
	    std::vector<std::string>{
	        "Command to 0/Status (to read counters, etc.), 1/Start, or 2/Halt (Default: "
	        "Status)",
	        "Data are SubEvents (Default: true)",
	        // "Number of [Sub]Events (Default: 1)",  // will be continuous!
	        "Starting Event Window Tag (Default: 0)",
	        "Match Event Tags (Default: false)",
	        // "Display Payload at GUI (Default: true)", // will be summary output
	        // "eventDuration (Default := 400)",
	        // "doNotReadBack (bool)",
	        "Save Binary Data to File (Default: false)",
	        "Save Binary Data Filename",
	        "Save Subevent Header to Binary File (Default: false)",
	        "Payload Packet Threshold for Saving Event (Default: 0)",
	        "EVB Mode (Default: false)",
	        "Merge Mode (Default: 0 := Off, 1 := Merge DTC1 into DTC0 even/odd Events, "
	        "2 := Merge DTC1 into DTC0 matching Events)",
	        "Check ROC Emulator Data (Default: false)",
	        "EVB Drain Only, no event assembly (Default: false)"
	        // "Software Generated Data Requests (bool)",
	        // "Do Not Send Heartbeats (bool)"
	    },
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Read a specified number of events from the Data DMA channel-0, and attempt to "
	    "validate data."
	    // "Send a request for a number of events and waits for the respective responses. "
	    // "Currently, the responses are simulated data (a counter)."
	);

	registerFEMacroFunction(
	    "DTC Write",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::WriteDTC),  // feMacroFunction
	    std::vector<std::string>{
	        "address", "writeData", "Do validation (Default := true)"},
	    std::vector<std::string>{"Status"},  // namesOfOutput
	    1,                                   // requiredUserPermissions
	    "*",
	    "This FE Macro writes to the DTC registers.");

	registerFEMacroFunction("DTC Read",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::ReadDTC),  // feMacroFunction
	                        std::vector<std::string>{"address"},  // namesOfInputArgs
	                        std::vector<std::string>{"readData"},
	                        1,  // requiredUserPermissions
	                        "*",
	                        "Read from the DTC Memory Map.");

	registerFEMacroFunction(
	    "Event Mode Required Mask Set",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetCFOEventModeRequiredMask),
	    std::vector<std::string>{"Event Mode Required Mask (Default := 0)"},
	    std::vector<std::string>{"Result"},
	    1,
	    "*",
	    "Set the Event Mode Required Mask used for Event Mode filtering. "
	    "A mask bit of 1 requires the corresponding Event Mode bit to also be 1.");

	registerFEMacroFunction("Event Mode Required Mask Read",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::ReadCFOEventModeRequiredMask),
	                        std::vector<std::string>{},
	                        std::vector<std::string>{"Event Mode Required Mask"},
	                        1,
	                        "*",
	                        "Readback the current DTC Event Mode Required Mask used for "
	                        "CFO Event Mode filtering.");

	registerFEMacroFunction(
	    "Loss-of-Lock Counter Reset",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ResetLossOfLockCounter),
	    std::vector<std::string>{},
	    std::vector<std::string>{"Upstream Rx Lock Loss Count"},
	    1,  // requiredUserPermissions
	    "*",
	    "Use this FE Macro to reset the Loss-of-Lock register counter to zero. Resetting "
	    "the DTC will also reset this register.");

	registerFEMacroFunction(
	    "Spy Buffer",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SpyBuffer),
	    std::vector<std::string>{},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Dump the current DAQ DMA C2S buffers to the log (mu2edev::spy with "
	    "once|wide|stacktrace flags), then issue a DTC SoftReset. Useful for "
	    "diagnosing parser desync — captures whatever is sitting in the DMA "
	    "buffers right now and resets the DTC so subsequent reads start clean.");

	registerFEMacroFunction(
	    "Release All Data DMA Buffers",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ReleaseAllDAQBuffers),
	    std::vector<std::string>{},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Release all currently-held DAQ DMA buffers back to the driver "
	    "(getDTC()->ReleaseAllBuffers(DTC_DMA_Engine_DAQ)).");

	registerFEMacroFunction(
	    "Get DTC Counters",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::DTCCounters),
	    std::vector<std::string>{},
	    std::vector<std::string>{"Protocol Counters", "Performance Counters"},
	    1,  // requiredUserPermissions
	    "*",
	    "Fetches data from all the counter registers in a human-readable format. "
	    "Counters include the number of bytes and packets transmitted and received over "
	    "ROC/CFO links since the last reset. "
	    "Also includes Event Builder, Jitter Attenuator, Emulated ROC delay, Heartbeat "
	    "packet and Data Header packet counters since last reset. ");

	registerFEMacroFunction("Get Link Lock Status",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::GetLinkLockStatus),
	                        std::vector<std::string>{},
	                        std::vector<std::string>{"Lock Status"},
	                        1,  // requiredUserPermissions
	                        "*",
	                        "Read the SERDES CDR Lock bit on all links.");

	registerFEMacroFunction(
	    "Configure DTC for HWDevmode",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::configureHardwareDevMode),
	    std::vector<std::string>{},
	    std::vector<std::string>{
	        "Setting the CFO emulated, DCS enabled and the retransmission off"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro prepares the DTC for HW Dev Mode (emulated CFO).");

	registerFEMacroFunction(
	    "Read Rx Diag FIFO",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::readRxDiagFIFO),
	    std::vector<std::string>{"LinkIndex"},
	    std::vector<std::string>{"Diagnostic RX FIFO"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro reads the ROC link RX diagnostic FIFO buffer from the SERDES. "
	    "When empty, the FIFO reports 0XDEADDEAD. <b>Note</b>: the FIFO must be read at "
	    "least once before valid data appears. "
	    "Reading the FIFO pulses the Read Enable input.");

	registerFEMacroFunction(
	    "Read Tx Diag FIFO",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::readTxDiagFIFO),
	    std::vector<std::string>{"LinkIndex"},
	    std::vector<std::string>{"Diagnostic TX FIFO"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro reads the ROC link TX diagnostic FIFO buffer from the SERDES. "
	    "When empty, the FIFO reports 0XDEADDEAD. <b>Note</b>: the FIFO must be read at "
	    "least once before valid data appears. "
	    "Reading the FIFO pulses the Read Enable input.");

	registerFEMacroFunction(
	    "Get DTC Errors",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::GetDTCErrors),
	    std::vector<std::string>{},
	    std::vector<std::string>{"DTC Errors"},
	    1,  // requiredUserPermissions
	    "*",
	    "Reads all DTC error registers (per-link flags, FIFO, EVB, SERDES latches, "
	    "counters, lock status, system health) and displays them in a compact grouped "
	    "format. Read-only — does not clear any register.");

	registerFEMacroFunction(
	    "Get RTF Interface Status",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::GetRTFInterfaceStatus),
	    std::vector<std::string>{},
	    std::vector<std::string>{"RTF Interface Status"},
	    1,  // requiredUserPermissions
	    "*",
	    "Displays CFO interface status/errors, RTF timing settings, "
	    "and the RTF_HIST_IDELAY register (histogram bins, IDELAY tap "
	    "readback, saturation info).");

	registerFEMacroFunction(
	    "RTF Marker Offset Apply",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::RTFMarkerOffsetApply),
	    std::vector<std::string>{},
	    std::vector<std::string>{"RTF Marker Offset Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Reads the CFO measured marker position (as shown by 'Get RTF Interface "
	    "Status') and sets the CFO Sample Permanent Offset to the implied ( ==> ) "
	    "value, centering the RTF marker.");

	registerFEMacroFunction(
	    "Fix CFO Clock Edge",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::FixCFOClockEdge),
	    std::vector<std::string>{},
	    std::vector<std::string>{"Fix CFO Clock Edge Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Checks the CFO interface sticky errors (as shown by 'Get RTF Interface "
	    "Status'). If RTFPhase, TxMarkers, or Rx-to-Tx shows an error, toggles the "
	    "current CFO clock edge (Control Register 0x9100 bit 5).");

	registerFEMacroFunction(
	    "EVB High Level Counters",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EVBHighLevelCounters),
	    std::vector<std::string>{},
	    std::vector<std::string>{"EVB High Level Counters"},
	    1,  // requiredUserPermissions
	    "*",
	    "Reads and displays the seven 16-bit EVB high-level word counters from "
	    "registers 0x9200 (ROC input / Self-transfer), 0x9204 (DDR FIFO write / "
	    "DDR->TX), 0x9208 (Buffer manager output / DMA output), and 0x920C (GBE RX).");

	std::stringstream feMacroTooltip;
	feMacroTooltip << "Sub-step 0: SoftReset + selective disable + passthrough. "
	               << "Sub-step 1: JA setup (if configure_clock_). "
	               << "Use -1 to run sub-steps 0 and 1 sequentially." << __E__;

	registerFEMacroFunction("Configure for Timing Chain",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::ConfigureForTimingChain),
	                        std::vector<std::string>{"StepIndex"},
	                        std::vector<std::string>{},
	                        1,
	                        "*" /*allowedCallingFEs*/,
	                        feMacroTooltip.str());  // requiredUserPermissions

	registerFEMacroFunction("Loopback CFO Emulator Test Run",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::CFOEmulatorLoopbackTest),
	                        std::vector<std::string>{},
	                        std::vector<std::string>{"Result"},
	                        1,  // requiredUserPermissions
	                        "*",
	                        "Executes a loopback test at the DTC's CFO emulator, and "
	                        "broadcasts loopback markers to all ROCs.");

	registerFEMacroFunction(
	    "Loopback CFO Emulator Multi Test Run",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::CFOEmulatorLoopbackTests),
	    std::vector<std::string>{"numberOfTests",
	                             "Write ROOT file (Default := false)",
	                             "ROOT file name (Default := loopback.root)"},
	    std::vector<std::string>{"Average", "Maximum", "Minimum"},
	    1,  // requiredUserPermissions
	    "*",
	    "Executes many loopback tests at the DTC's CFO emulator, and broadcasts loopback "
	    "markers to all ROCs, and returns the average result.");

	registerFEMacroFunction(
	    "Loopback Manual Setup",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ManualLoopbackSetup),
	    std::vector<std::string>{"setAsPassthrough (Default := false)"},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Toggles the DTC CFO loopback mode. "
	    "If <b>setAsPassthrough</b> is enabled, CFO loopback is disabled and CFO markers "
	    "will be transmitted to the next DTC (Normal operation). "
	    "If <b>setAsPassthrough</b> is disabled, CFO loopback is enabled and the CFO "
	    "Link "
	    "SERDES output is routed back to the source. "
	    "The loopback functionality is managed through the DTC Control Register bit 28.");

	registerFEMacroFunction(
	    "Enable/Disable DTC Link",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EnableDTCLink),
	    std::vector<std::string>{"Target Link or Mask (Default = -1 := all configured "
	                             "ROC links, or 0x11111111 := all)",
	                             "Set Link Tx Enable (Default := false)",
	                             "Set Link Rx Enable (Default := false)"},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro independently sets Tx and Rx enable for a target DTC Link 0-7 "
	    "(i.e., 0-5 ROCs, 6 CFO, 7 EVB), the links of all configured ROCs with -1, or a "
	    "link mask with one nibble per link (e.g. 0x100 := link 2, 0x11111111 := all). "
	    "Both settings are applied; false disables the corresponding direction.");

	registerFEMacroFunction(
	    "Reset ALL (CFO/ROC/EVB) DTC Links",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ResetDTCLinks),
	    std::vector<std::string>{},
	    std::vector<std::string>{},
	    1,  // requiredUserPermissions
	    "*",
	    "This FE Macro resets the SERDES TX/RX links and then the SERDES.");

	//------------------

	registerFEMacroFunction(
	    "Reset CFO Link Rx",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ResetCFOLinkRx),  // feMacroFunction
	    std::vector<std::string>{},                  // namesOfInputArgs
	    std::vector<std::string>{},
	    1,  // requiredUserPermissions
	    "*",
	    "Reset the CFO SERDES RX interface.");
	registerFEMacroFunction(
	    "Reset CFO Link Tx",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ResetCFOLinkTx),  // feMacroFunction
	    std::vector<std::string>{},                  // namesOfInputArgs
	    std::vector<std::string>{},
	    1,  // requiredUserPermissions
	    "*",
	    "Reset the CFO SERDES TX interface.");
	registerFEMacroFunction(
	    "Reset CFO Link Rx PLL",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ResetCFOLinkRxPLL),  // feMacroFunction
	    std::vector<std::string>{},                     // namesOfInputArgs
	    std::vector<std::string>{},
	    1,  // requiredUserPermissions
	    "*",
	    "Reset the CFO SERDES RX PLL.");
	registerFEMacroFunction(
	    "Reset CFO Link Tx PLL",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ResetCFOLinkTxPLL),  // feMacroFunction
	    std::vector<std::string>{},                     // namesOfInputArgs
	    std::vector<std::string>{},
	    1,  // requiredUserPermissions
	    "*",
	    "Reset the CFO SERDES TX PLL.");

	//------------------

	// registerFEMacroFunction(
	// 	"Reset EVB Link Rx",
	// 		static_cast<FEVInterface::frontEndMacroFunction_t>(
	// 				&DTCFrontEndInterface::ResetEVBLinkRx),            // feMacroFunction
	// 				std::vector<std::string>{},  // namesOfInputArgs
	// 				std::vector<std::string>{},
	// 				1,  // requiredUserPermissions
	// 				"*",
	// 				"Reset the EVB SERDES RX interface."
	// );
	// registerFEMacroFunction(
	// 	"Reset EVB Link Tx",
	// 		static_cast<FEVInterface::frontEndMacroFunction_t>(
	// 				&DTCFrontEndInterface::ResetEVBLinkTx),            // feMacroFunction
	// 				std::vector<std::string>{},  // namesOfInputArgs
	// 				std::vector<std::string>{},
	// 				1,  // requiredUserPermissions
	// 				"*",
	// 				"Reset the EVB SERDES RX interface."
	// );
	// registerFEMacroFunction(
	// 	"Reset EVB Link Rx/Tx PLL",
	// 		static_cast<FEVInterface::frontEndMacroFunction_t>(
	// 				&DTCFrontEndInterface::ResetEVBLinkRxTxPLL),            // feMacroFunction
	// 				std::vector<std::string>{},  // namesOfInputArgs
	// 				std::vector<std::string>{},
	// 				1,  // requiredUserPermissions
	// 				"*",
	// 				"Reset the EVB SERDES RX/TX PLL."
	// );

	registerFEMacroFunction(
	    "Get DTC ID and Hardware EVB Info",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::GetDTCIdAndEVBInfo),  // feMacroFunction
	    std::vector<std::string>{},                      // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Read the fields of the DTC ID and EVB Info register.");

	registerFEMacroFunction(
	    "Set DTC ID and Hardware EVB Info",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetDTCIdAndEVBInfo),  // feMacroFunction
	    std::vector<std::string>{"DTC ID",
	                             "EVB Mode",
	                             "EVB Partition ID",
	                             "EVB Self MAC Address Last Byte",
	                             "EVB Dead Time in Cluster",
	                             "EVB Number of DTCs in Cluster",
	                             "EVB Cluster Base DTC MAC Address"},  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Read the fields of the DTC ID and EVB Info register.");

	registerFEMacroFunction(
	    "EVB Init",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EVBInit),  // feMacroFunction
	    std::vector<std::string>{
	        "EVB Number of DTCs in Cluster (Default := 1)",
	        "EVB Cluster Base DTC Address as hostname (e.g. "
	        "calo-01, trk-04) (Default := "
	        "auto)",
	        "EVB Interpacket Gap in GbE TX clocks (Default := no "
	        "change)",
	        "EVB Partition ID (Default := 0x99)",
	        "EVB Idle Packet Words (8-byte words, Default := no change)",
	        "EVB Idle Burst per Dest Window (Default := no change)",
	        "EVB Skipped Nodes as CSV of hostnames or DTCs (e.g. trk-09, trk-10-DTC0) "
	        "(Default := none)"},  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Configure EVB registers from hostname-derived addresses (DTC ID, MAC, Mode=0), "
	    "enable the EVB link, and issue a Soft Reset. "
	    "Nodes or DTCs in the skipped list get no address: every DTC above them in the "
	    "same subsystem moves down by 2 per skipped node or 1 per skipped DTC, so the "
	    "DTCs present have consecutive addresses. Give the same list to every DTC. "
	    "On a DTC that is itself in the list, EVB Init only turns its EVB link off (Tx "
	    "and Rx) "
	    "and returns; it sets no address and sends no Soft Reset. "
	    "Names in the list ignore case, '-' and '_', so Trk14_DTC1 and trk-14-DTC1 are "
	    "the same DTC. "
	    "Set the EVB partition ID (0-255, default 0x99; register 0x9154 bits [15:8]). "
	    "Optionally set the EVB interpacket gap (0x915C [15:8]), "
	    "idle-packet payload size in 8-byte words (0x915C [31:16], reset 0x0c), "
	    "and idle-burst count per destination window (0x9170 [15:0], 0 or 1 = one per "
	    "window).");

	registerFEMacroFunction(
	    "EVB Status",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EVBStatus),  // feMacroFunction
	    std::vector<std::string>{"Read TX History Entries (0x91F0; advances the hardware "
	                             "pointer, Default := only when frozen)"},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Display all EVB counters: config (0x9154/0x9158), the CFO link sticky error "
	    "check (same flags and counts as Get RTF Interface Status; DTC Soft Reset clears "
	    "them, so read this before the next reset), error/status flags (0x9370), "
	    "retransmission (0x9174), TX packet history (0x925C/0x91F0: frozen state and the "
	    "packets "
	    "around the first drop), pipeline word counters (0x9200-0x920C), and per-DTC "
	    "BRAM stats "
	    "(types 0x0-0xA via 0x9160).");

	registerFEMacroFunction(
	    "EVB Timing Chain Readout",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EVBTimingChainReadout),
	    std::vector<std::string>{},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Short readout of CFO timing-chain counters (0x9398, 0xA418, 0x9668, 0x966C, "
	    "0x96A8, 0x96AC, 0x9688, 0x915C, 0x9158, 0x9370, 0x9174), the 8-source "
	    "travel-time row (type 6 via 0x9160), and the retransmission refusal registers "
	    "(0x924C-0x927C). Read BEFORE SoftReset after each run.");

	registerFEMacroFunction(
	    "Exercise Link 7 Reset",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ExerciseLink7Reset),  // feMacroFunction
	    std::vector<std::string>{"Include SoftReset step 5 (Default := true)",
	                             "Step 5 hold time in seconds (Default := 5)"},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Bench check of the link-7 (10GbE EVB) reset, 0x9118 bit 7 (restarts the TX/RX "
	    "start-up sequencers; GT and PLL stay up), per the "
	    "EVB3_link7_reset_software_handoff "
	    "verification table steps 1-6. Run on ONE DTC "
	    "with the run stopped and both DTCs CDR LOCKED; the peer DTC is found "
	    "automatically "
	    "and read for step 2/4. Every step reports PASS/FAIL against the expected value "
	    "and "
	    "the register dump for both DTCs. Bit 7 is always released before returning, "
	    "even "
	    "on error. Does not run EVB Init (step 7); run that separately afterwards.");

	registerFEMacroFunction(
	    "EVB Start-Gate Ignore Mask",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetEVBStartGateIgnoreMask),  // feMacroFunction
	    std::vector<std::string>{
	        "0x9370 error bits to ignore (hex, Default := 0 = none)"},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Operator override for this otsdaq session only: 0x9370 sticky-error bits [15:0] "
	    "that the EVB buffer-test start gate and run-validity check will ignore on THIS "
	    "DTC, "
	    "in addition to the per-bitfile known-defect list. Use e.g. 0x2000 to ignore bit "
	    "13 "
	    "(RX_FCS_BAD) on a new bitfile while the hardware agent rules on it. The bits "
	    "are "
	    "still read and printed in every EVB Status and run report; only the pass/fail "
	    "decision changes. 0 clears the override. Run on each DTC you want it to apply "
	    "to. "
	    "Cleared on otsdaq restart; not saved anywhere.");

	//------------------
	registerFEMacroFunction(
	    "EVB Planning Gap Read or Set",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EVBPlanningGapReadOrSet),
	    std::vector<std::string>{
	        "Planning Gap in 10GbE transmit clocks (0x92C4[9:0]. Reset 254. Default := "
	        "no change)",
	        "Sender Control as hex (0x9178 whole word. Bits [23:22] clock markers per "
	        "send window 0 = 4 1 = 3 2 = 2 3 = 1. Default := no change)"},
	    std::vector<std::string>{"Planning Gap", "Markers Per Send Window", "Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "For the CFO clock marker spacing scan. Reads, and with a value in an input "
	    "first writes and reads back, "
	    "the gap between clock markers the EVB sender plans its send window with "
	    "(0x92C4[9:0]) and the sender "
	    "control word (0x9178, which holds the clock markers per send window). The gap "
	    "must match the CFO's "
	    "clock marker spacing: floor(ticks x 25 / 6.206) - 4. Both take effect at the "
	    "next SoftReset. "
	    "Write the same values on all DTCs.");

	registerFEMacroFunction(
	    "EVB Marker Delay Read or Set",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::EVBMarkerDelayReadOrSet),
	    std::vector<std::string>{
	        "Marker Delay Offset (0x92B8[8:0]; 0..300 in 5 ns steps, Default := no "
	        "change)"},
	    std::vector<std::string>{"EVB Link Enabled",
	                             "EVB Address",
	                             "EVB Start Node",
	                             "EVB Node Count",
	                             "Markers Per Send Window",
	                             "Marker Delay Offset",
	                             "Offset Row",
	                             "Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Returns, as plain numbers for other FE Macros (the CFO's 'EVB Marker Delay "
	    "Calibrate' uses this): whether the EVB link is on, this DTC's EVB address, the "
	    "start node and node count, the clock markers per send window (0x9178[23:22]), "
	    "the marker delay offset "
	    "(0x92B8[8:0]) and the send "
	    "window offset row (stats type 0x6 via 0x9160, one signed value per DTC of the "
	    "cluster, as it stands after the last run). With a value in the input it first "
	    "writes the marker delay offset (takes effect at the next SoftReset) and returns "
	    "the value read back. A DTC whose EVB link is off is not written and its row is "
	    "not read.");

	//------------------
	registerFEMacroFunction(
	    "EVB Idle Packet Setup",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetupEVBIdlePackets),  // feMacroFunction
	    std::vector<std::string>{
	        "Idle Payload Words (8-byte words, keep 12..197, Default := no change)",
	        "Interpacket Gap in GbE TX clocks (keep >= 12, Default := no change)",
	        "Idles per Dest Window (0x9170; 0 or 1 = one, N = up to N, Default := no "
	        "change)",
	        "Dead Time at Window Switch in GbE TX clocks (0x9158[31:16], Default := no "
	        "change)",
	        "Self Chunk Cap in 8-byte words (0x9178[15:0]; 0 = whole record, reset 1024, "
	        "Default := no change)",
	        "Remote Chunk Control (0x917C whole word, hex: hold clocks [31:16], min "
	        "remote chunk words [15:0]; reset 0x04000080; build 3+, Default := no "
	        "change)",
	        "SoftReset first (Default := false)",
	        "Second Credit Read (0x9178[16]; 1 = sender reads its send credit again "
	        "inside its window when it has run out, 0 = off, Default := no change)",
	        "Marker Delay Offset (0x915C[7:0]; 0..255 in 5 ns steps, delays the clock "
	        "markers before the EVB sender sees them, needs a SoftReset after, Default "
	        ":= no change)",
	        "Sender Control (0x9178 whole word, hex: self chunk cap [15:0], second "
	        "credit read [16], short last frame [17], measured window [18]; load value "
	        "0x00000400, Default := no change)"},
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Knobs for the pure-idle link test (EVB3_software_status_registers.md): idle "
	    "frame "
	    "size and rate without any data in the loop. Sets 0x915C (idle words, gap), "
	    "0x9170 "
	    "(idles per window) and 0x9158[31:16] (dead time), each read-modify-write, and "
	    "prints "
	    "the resulting frame size, idles per window and packets/s per direction. Limits "
	    "(hw agent 2026-10-07): 12..197 idle words (smaller = runt the switch drops, "
	    "larger "
	    "= 0x9370 bit 11 no longer means length mismatch), gap >= 12, dead time 0xFFFF "
	    "is "
	    "a special one-frame-per-marker mode. Also sets the self chunk cap 0x9178 (live) "
	    "for "
	    "the data-rate study. Run on every DTC in the cluster. Then run a "
	    "fixed time, freeze with TX disable only (0x9114 bit 7) and compare TxCount / "
	    "TxIdleCount with the switch counters and the peer's RxIdleCount.");

	//------------------

	registerFEMacroFunction(
	    "CFO Interface (Emulation) Setup",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetupCFOInterface),  // feMacroFunction
	    std::vector<std::string>{
	        "Put DTC in CFO Emulation Mode (Default := false)",
	        "Also setup Jitter Attenuator (Default := false)",
	        "Set Link RX/TX Enable (Default := false)",
	        "Enable Auto-generation of Data Request Packets (Default := false)",
	        "Force External CFO Sample Clock Edge (0 for posedge, 1 for "
	        "negedge, 2 for auto-find, Default := 0)",
	        "Permanent Offset (-2 to 2, Default := 0)",
	        "IDELAY Tap Value (0-31, Default := -1 do nothing)",
	        "RTF 40MHz Sample Edge (0 for negedge, 1 for posedge, Default := 0)",
	    },  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Select or Deselect the CFO Emulator to take priority over the Link-6 external "
	    "CFO. When selected, the CFO timing link, Link-6, will be ignored.");

	registerFEMacroFunction(
	    "CFO Emulator On/Off Spill Emulation Setup",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetCFOEmulatorOnOffSpillEmulation),  // feMacroFunction
	    std::vector<std::string>{
	        "Enable CFO Emulator (Default := true)",
	        "Number of 1.4s super cycle repetitions (0 := infinite)",
	        "Starting Event Window Tag (Default or -1 := start from 0 and continue)",
	        "Enable Auto-generation of Data Request Packets (Default := false)",
	        "Enable Clock Markers (Default := false)",
	        "Use Detached Buffer Test (Default := false)",
	        "For Detached Buffer Test, Save Binary Data to File (Default: false)",
	        "For Detached Buffer Test, Save Binary Data Filename",
	        "For Detached Buffer Test, Save Subevent Header to Binary File (Default: "
	        "false)",
	        "For Detached Buffer Test, Do NOT Reset Counters (Default: false)",
	        "For Detached Buffer Test, Skip-by-32 to Emulate Event Building (Default: "
	        "false)",
	        "For Detached Buffer Test, Payload Packet Threshold for Saving Event "
	        "(Default: 0)",
	        "For Detached Buffer Test, EVB Mode (Default: false)"},  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Enable/Disable the CFO Emulator. Disabling turns off output of emulated Event "
	    "Window Markers, timing markers, and Heartbeat Packets. " /* feMacroTooltip */
	    "Enabling turns on emulated Event Window generation and timing markers based on "
	    "the CFO emulator parameters.");
	registerFEMacroFunction(
	    "CFO Emulator Fixed-width Event Window Emulation Setup",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SetCFOEmulatorFixedWidthEmulation),  // feMacroFunction
	    std::vector<std::string>{
	        "Enable CFO Emulator (Default := true)",
	        "Fixed-width Event Window Duration (s, ms, us, ns, and clocks allowed) "
	        "[clocks := 25ns]",
	        "Number of Event Window Markers to generate (0 := infinite)",
	        "Starting Event Window Tag (Default or -1 := start from 0 and continue)",
	        "Event Window Mode (Default := 1)",
	        "Enable Auto-generation of Data Request Packets (Default := false)",
	        "Enable Clock Markers (Default := false)",
	        "Use Detached Buffer Test (Default := false)",
	        "For Detached Buffer Test, Save Binary Data to File (Default: false)",
	        "For Detached Buffer Test, Save Binary Data Filename",
	        "For Detached Buffer Test, Save Subevent Header to Binary File (Default: "
	        "false)",
	        "For Detached Buffer Test, Do NOT Reset Counters (Default: false)",
	        "For Detached Buffer Test, Skip-by-32 to Emulate Event Building (Default: "
	        "false)",
	        "For Detached Buffer Test, Payload Packet Threshold for Saving Event "
	        "(Default: 0)",
	        "For Detached Buffer Test, EVB Mode (Default: false)"},  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Enable/Disable the CFO Emulator. Disabling turns off output of emulated Event "
	    "Window Markers, timing markers, and Heartbeat Packets. " /* feMacroTooltip */
	    "Enabling turns on emulated Event Window generation and timing markers based on "
	    "the CFO emulator parameters.");
	registerFEMacroFunction(
	    "DTC Software Data Request",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::SoftwareDataRequest),  // feMacroFunction
	    std::vector<std::string>{"Event Window Tag"},     // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Send a software DR from the DTC.");

	registerFEMacroFunction(
	    "DTC Punched Clock",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::PunchedClock),              // feMacroFunction
	    std::vector<std::string>{"Enable (Default := true)"},  // namesOfInputArgs
	    std::vector<std::string>{},
	    1,  // requiredUserPermissions
	    "*",
	    "Punched Clock Enable/Disable.");

	registerFEMacroFunction(
	    "Program ROCs",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ProgramROCs),  // feMacroFunction
	    std::vector<std::string>{
	        //First, only write the bitfile, manually readback .. do not reprogram yet!
	        "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := "
	        "all)",
	        "Path to Directory map file (Default := do not use)",
	        "Write Directory map to SPI Flash (Default := false)",
	        "Verify Directory map (Default := false)",
	        "Image Index (Default := 0)",
	        "Path to Bitfile (Default := do not write bitfile, only program from Image "
	        "Index)",
	        "Write Bitfile to SPI Flash (Default := false)",
	        "For Debug, force Write size (Default := do not force)",
	        "Verify with Bitfile Readback (Default := false)",
	        "Do program from Image Index (Default := false)",
	    },  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Program one or many ROCs with an indexed image in the SPI, or the bitfile at a "
	    "specified filepath. Use Link=7 with Mask to choose more than 1 ROC manually "
	    "with the mask.");

	registerFEMacroFunction(
	    "Program ROCs Safe",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &DTCFrontEndInterface::ProgramROCsSafe),  // feMacroFunction
	    std::vector<std::string>{
	        "Target ROC or Mask (Default = -1 := all ROCs, or 0x111111 := all)",
	        "Path to SPI image file (.spi)",
	        "Expected SHA-256 of the SPI image (Default := read the .sha256 file next to "
	        "the image)",
	        "SPI flash start address (Default := 0x1010000)",
	        "Write the image to the SPI flash (Default := true; false = only verify the "
	        "flash against the file)",
	        "Program the FPGA after a verified upload (Default := false)",
	        "Expected firmware version after programming, e.g. 0x0108 (Default := 0, do "
	        "not check)",
	        "Seconds to wait after pausing slow controls (Default := 5)",
	    },  // namesOfInputArgs
	    std::vector<std::string>{"Result"},
	    1,  // requiredUserPermissions
	    "*",
	    "Upload an SPI image to the selected ROCs in 64 kB segments, each erased, "
	    "written, verified against the "
	    "file (CRC by the MiV, or read-back with an older MiV) and retried; never below "
	    "0x1010000 (directory, "
	    "golden). Optionally program (IAP) only the ROCs whose whole image verified; the "
	    "MiV authenticates it "
	    "first. The slow controls of this DTC are paused for the whole macro and "
	    "restored at the end; commands "
	    "and replies are exchanged under the DTC DCS lock.");

	registerFEMacroFunction("Validate DTC Control Registers",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &DTCFrontEndInterface::ValidateDTCControlRegisters),
	                        std::vector<std::string>{},          // input arguments
	                        std::vector<std::string>{"Status"},  // outputs
	                        1,  // requiredUserPermissions
	                        "*",
	                        "Tests each DTC Control Register (address 0x9100)");

	{  //add ROC FE Macros
		__FE_COUT__ << "Getting children ROC FEMacros..." << __E__;
		rocFEMacroMap_.clear();

		//first check if all ROCs are the same plugin type
		//	if they are, use ROC_UID to target -1 or individual ROC and only make one FE Macro entry to reprent all ROCs
		bool        allROCsAreSameType = true;
		std::string pluginType         = "";
		for(auto& roc : rocs_)
		{
			if(pluginType == "")
			{
				pluginType = roc.second->getInterfaceType();
				__FE_COUT__ << "First ROC plugin type is '" << pluginType << "'" << __E__;
			}
			else if(pluginType != roc.second->getInterfaceType())
			{
				allROCsAreSameType = false;
				__FE_COUT__ << "Not all ROCs are the same plugin type, so individual FE "
				               "Macros will be created."
				            << __E__;
				break;
			}
		}  //end check for same ROC plugin type

		for(auto& roc : rocs_)
		{
			auto feMacros = roc.second->getMapOfFEMacroFunctions();
			for(auto& feMacro : feMacros)
			{
				__FE_COUTT__ << roc.first << "::" << feMacro.first << __E__;

				if(!allROCsAreSameType)
				{
					//make DTC FEMacro forwarding to ROC FEMacro
					std::string macroName = "Link" +
					                        std::to_string(roc.second->getLinkID()) +
					                        "_" + roc.first + "_" + feMacro.first;
					__FE_COUTTV__(macroName);
					std::vector<std::string> inputArgs, outputArgs;
					for(auto& inArg : feMacro.second.namesOfInputArguments_)
						inputArgs.push_back(inArg);
					for(auto& outArg : feMacro.second.namesOfOutputArguments_)
						outputArgs.push_back(outArg);

					__FE_COUTTV__(StringMacros::vectorToString(inputArgs));
					__FE_COUTTV__(StringMacros::vectorToString(outputArgs));

					rocFEMacroMap_.emplace(std::make_pair(
					    macroName, std::make_pair(roc.first, feMacro.first)));

					registerFEMacroFunction(
					    macroName,
					    static_cast<FEVInterface::frontEndMacroFunction_t>(
					        &DTCFrontEndInterface::RunROCFEMacro),
					    inputArgs,
					    outputArgs,
					    1);  // requiredUserPermissions
				}
				else  //allROCsAreSameType
				{
					//make DTC FEMacro forwarding to ROC FEMacro
					std::string macroName = "ROC FEMacro - " + feMacro.first;
					__FE_COUTTV__(macroName);
					std::vector<std::string> inputArgs, outputArgs;
					//take ROC target as parameter for ROC FE Macros (allow -1 as wildcard for all configured ROCs)
					inputArgs.push_back(
					    "Target ROC or Mask (Default = -1 := all configured ROCs, or "
					    "0x111111 := "
					    "all)");
					for(auto& inArg : feMacro.second.namesOfInputArguments_)
						inputArgs.push_back(inArg);
					outputArgs.push_back(
					    "Target ROC");  //for display (especially to see which ROCs were targeted with -1)
					for(auto& outArg : feMacro.second.namesOfOutputArguments_)
						outputArgs.push_back(outArg);
					outputArgs.push_back(
					    ROC_LINK_SUMMARY_ARG);  //per-link OK/FAILED summary when running many ROCs

					__FE_COUTTV__(StringMacros::vectorToString(inputArgs));
					__FE_COUTTV__(StringMacros::vectorToString(outputArgs));

					rocFEMacroMap_.emplace(std::make_pair(
					    macroName,
					    std::make_pair("" /* no ROC id, because applies to all */,
					                   feMacro.first)));

					registerFEMacroFunction(
					    macroName,
					    static_cast<FEVInterface::frontEndMacroFunction_t>(
					        &DTCFrontEndInterface::RunROCFEMacro),
					    inputArgs,
					    outputArgs,
					    1);  // requiredUserPermissions
				}
			}

			if(allROCsAreSameType)
			{
				__FE_COUT__ << "All ROCs are same plugin type, so defined by first ROC."
				            << __E__;
				break;
			}
		}
	}  //end add ROC FE Macros

	CFOandDTCCoreVInterface::registerCFOandDTCFEMacros();

	__FE_COUT__ << "Done registering DTC FE Macros. Total macro count = "
	            << mapOfFEMacroFunctions_.size() << __E__;
}  // end registerFEMacros()

//==============================================================================
void DTCFrontEndInterface::configureSlowControls(void)
{
	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;

	bool slowControlsEnable = true;
	try
	{
		slowControlsEnable = getSelfNode().getNode("SlowControlsEnable").getValue<bool>();
	}
	catch(...)
	{
		__FE_COUT__ << "Missing `slowControlsEnable` in configuration, "
		               "slowControlsEnable defaults to "
		            << slowControlsEnable << __E__;
	}

	if(!slowControlsEnable)
	{
		__FE_COUT__ << "Slow controls are disabled..." << __E__;
		return;
	}
	__FE_COUT__ << "Configuring slow controls..." << __E__;

	// parent configure adds DTC slow controls channels
	FEVInterface::configureSlowControls();  // also resets mapOfSlowControlsChannels_

	__FE_COUT__ << "DTC '" << getInterfaceUID()
	            << "' slow controls channel count (BEFORE considering ROCs): "
	            << getSlowControlsChannelCount() << __E__;

	for(auto& roc : rocs_)
	{
		__FE_COUT__ << "Configuring DTC '" << getInterfaceUID() << "' ROC '"
		            << roc.second->getInterfaceUID() << "' slow controls..." << __E__;
		roc.second->configureSlowControls();
	}

	__FE_COUT__ << "DTC '" << getInterfaceUID()
	            << "' slow controls channel count (AFTER considering ROCs): "
	            << getSlowControlsChannelCount() << __E__;

	__FE_COUT__ << "Done configuring DTC+ROC slow controls." << __E__;
}  // end configureSlowControls()

//==============================================================================
// virtual in case channels are handled in multiple maps, for example
void DTCFrontEndInterface::resetSlowControlsChannelIterator(void)
{
	// call parent
	FEVInterface::resetSlowControlsChannelIterator();
	for(auto& roc : rocs_)
		roc.second->resetSlowControlsChannelIterator();
}  // end resetSlowControlsChannelIterator()

//==============================================================================
// virtual in case channels are handled in multiple maps, for example
FESlowControlsChannel* DTCFrontEndInterface::getNextSlowControlsChannel(void)
{
	// if not finished with DTC slow controls channels, return next DTC channel
	FESlowControlsChannel* nextSlowControlsChannel =
	    FEVInterface::getNextSlowControlsChannel();
	if(nextSlowControlsChannel != nullptr)
		return nextSlowControlsChannel;

	// else if finished with DTC slow controls channels, move on to ROC list

	for(auto& roc : rocs_)
	{
		nextSlowControlsChannel = roc.second->getNextSlowControlsChannel();
		if(nextSlowControlsChannel != nullptr)
			return nextSlowControlsChannel;
	}

	// else no more channels
	return nullptr;
}  // end getNextSlowControlsChannel()

//==============================================================================
// virtual in case channels are handled in multiple maps, for example
unsigned int DTCFrontEndInterface::getSlowControlsChannelCount(void)
{
	unsigned int rocChannelCount = 0;
	for(auto& roc : rocs_)
		rocChannelCount += roc.second->getSlowControlsChannelCount();
	return mapOfSlowControlsChannels_.size() + rocChannelCount;
}  // end getSlowControlsChannelCount()

//==============================================================================
void DTCFrontEndInterface::createROCs(void)
{
	rocs_.clear();

	auto rocLink = Configurable::getSelfNode().getNode("LinkToROCGroupTable");
	if(rocLink.isDisconnected())
	{
		__FE_COUT__ << "No ROC link table found, so no ROCs will be created." << __E__;
		return;
	}

	std::vector<std::pair<std::string, ConfigurationTree>> rocChildren =
	    rocLink.getChildren();

	// instantiate vector of ROCs
	for(auto& roc : rocChildren)
		if(roc.second.getNode("Status").getValue<bool>())
		{
			__FE_COUT__
			    << "ROC Plugin Name: "
			    << roc.second.getNode("ROCInterfacePluginName").getValue<std::string>()
			    << std::endl;
			__FE_COUT__ << "ROC Name: " << roc.first << std::endl;

			try
			{
				__FE_COUTV__(theXDAQContextConfigTree_.getValueAsString());
				__FE_COUTV__(
				    roc.second.getNode("ROCInterfacePluginName").getValue<std::string>());

				// Note: FEVInterface makeInterface returns a unique_ptr
				//	and we want to verify that ROCCoreVInterface functionality
				//	is there, so we do an intermediate dynamic_cast to check
				//	before placing in a new unique_ptr of type ROCCoreVInterface.
				std::unique_ptr<FEVInterface> tmpVFE = makeInterface(
				    roc.second.getNode("ROCInterfacePluginName").getValue<std::string>(),
				    roc.first,
				    theXDAQContextConfigTree_,
				    (theConfigurationPath_ + "/LinkToROCGroupTable/" + roc.first));

				// setup parent supervisor of FEVinterface (for backwards compatibility, left out of constructor), moved to virtual setParentPointers()
				tmpVFE->setParentPointers(parentSupervisor_, parentInterfaceManager_);

				ROCCoreVInterface& tmpRoc = dynamic_cast<ROCCoreVInterface&>(
				    *tmpVFE);  // dynamic_cast<ROCCoreVInterface*>(tmpRoc.get());

				// setup other members of ROCCore (for interface plug-in compatibility, left out of constructor)

				uint8_t roc_link_i = static_cast<uint8_t>(tmpRoc.getLinkID());
				bool    enabled    = ((roc_mask_ >> roc_link_i) & 1);
				bool    emulated   = ((roc_emulated_mask_ >> roc_link_i) & 1);
				__FE_COUT__ << "roc[" << (int)roc_link_i << "] enabled " << enabled
				            << " emulated " << emulated << __E__;
				tmpRoc.emulatedInDTC_ = emulated;
				tmpRoc.thisDTC_       = thisDTC_;
				tmpRoc
				    .onDTCReady();  // can be overridden by inheriting class to know when thisDTC_ is ready to use (which is after the ROC constructor completes)

				rocs_.emplace(std::pair<std::string, std::unique_ptr<ROCCoreVInterface>>(
				    roc.first, &tmpRoc));
				tmpVFE.release();  // release the FEVInterface unique_ptr, so we are left
				                   // with just one
				__FE_COUTV__(rocs_.at(roc.first)->parentSupervisor_);
			}
			catch(const cet::exception& e)
			{
				__FE_SS__ << "Failed to instantiate plugin named '" << roc.first
				          << "' of type '"
				          << roc.second.getNode("ROCInterfacePluginName")
				                 .getValue<std::string>()
				          << "' due to the following error: \n"
				          << e.what() << __E__;
				__FE_SS_THROW__;
			}
			catch(const std::bad_cast& e)
			{
				__SS__ << "Cast to ROCCoreVInterface failed! Verify the plugin inherits "
				          "from ROCCoreVInterface."
				       << __E__;
				ss << "Failed to instantiate plugin named '" << roc.first << "' of type '"
				   << roc.second.getNode("ROCInterfacePluginName").getValue<std::string>()
				   << "' due to the following error: \n"
				   << e.what() << __E__;

				__FE_SS_THROW__;
			}
		}

	__FE_COUT__ << "Done creating " << rocs_.size() << " ROC(s)" << std::endl;
}  // end createROCs()

//==================================================================================================
// recordROCFirmwareVersion
//	Called as each ROC is configured (link ready): the ROC's own getFirmwareVersion() is read once
//	and kept for the run record (getRunConditions). A ROC type without a version read is recorded
//	as unavailable, never failing the Configure.
void DTCFrontEndInterface::recordROCFirmwareVersion(const std::string& rocUID,
                                                    ROCCoreVInterface& roc)
{
	try
	{
		rocFirmwareVersions_[rocUID] = roc.getFirmwareVersion();
	}
	catch(const std::exception& e)
	{
		rocFirmwareVersions_[rocUID] = std::string("unavailable: ") + e.what();
	}
}  // end recordROCFirmwareVersion()

//==================================================================================================
// getRunConditions
//	{<firmware identity cached at Configure>, "dtc_id": ..., "link_enables": ..., "rocs": {"<ROC UID>":
//	{"firmware_version": ...}, ...}}, recorded with each run by the Gateway's Run Info plugin.
std::string DTCFrontEndInterface::getRunConditions(void)
{
	std::string runConditionsJson = CFOandDTCCoreVInterface::getRunConditions();
	if(runConditionsJson.empty())
		return "";  //not configured yet

	std::string dtcMembers = "";
	try
	{
		dtcMembers += ", \"dtc_id\": \"" + std::to_string(getDTC()->ReadDTCID()) + "\"";
		std::stringstream linkEnables;
		linkEnables << "0x" << std::hex << getDTC()->ReadLinkEnabledData();
		dtcMembers += ", \"link_enables\": \"" + linkEnables.str() + "\"";
	}
	catch(const std::exception& e)
	{
		dtcMembers += ", \"dtc_registers\": \"unavailable: " +
		              StringMacros::escapeJSONStringEntities(e.what()) + "\"";
	}

	if(rocFirmwareVersions_.size())
	{
		std::string rocsJson = "";
		for(const auto& [rocUID, firmwareVersion] : rocFirmwareVersions_)
			rocsJson += (rocsJson.size() ? ", " : "") + std::string("\"") +
			            StringMacros::escapeJSONStringEntities(rocUID) +
			            "\": {\"firmware_version\": \"" +
			            StringMacros::escapeJSONStringEntities(firmwareVersion) + "\"}";
		dtcMembers += ", \"rocs\": {" + rocsJson + "}";
	}

	// insert the DTC members before the closing brace of the core JSON object
	return runConditionsJson.substr(0, runConditionsJson.rfind('}')) + dtcMembers + "}";
}  // end getRunConditions()

//==================================================================================================
void DTCFrontEndInterface::configure(void)
try
{
	__FE_COUTV__(getSubsystemIterationIndexString());
	__FE_COUTV__(getIterationIndex());
	__FE_COUTV__(getSubIterationIndex());

	if(isFirstIteration())
	{
		recordTimeAlive();
		cacheFirmwareRunConditions();
		rocFirmwareVersions_.clear();  //refilled as each ROC is configured
		resetConfigPhase();
		configSubsystemIterationTurn_ = (unsigned int)-1;
		timing_chain_first_substep_   = -1;
	}

	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;

	testAndUpdateTimeAlive("Configure");

	__FE_COUTV__(operatingMode_);

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__ << "Configuring for hardware development mode!" << __E__;
		configureHardwareDevMode();
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC ||
	        operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		__FE_COUT_INFO__ << "Configuring for Event Building mode!" << __E__;
		configureEventBuildingMode();
	}
	// else if(operatingMode_ == "LoopbackMode")
	// {
	//	__FE_COUT_INFO__ << "Configuring for Loopback mode!" << __E__;
	//	configureLoopbackMode();
	// }
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	return;

	// /////////////////////////////
	// /////////////////////////////
	// ///////////////////////////// old configure
	// ///////////////////////////// old configure
	// ///////////////////////////// old configure
	// ///////////////////////////// old configure
	// /////////////////////////////
	// /////////////////////////////

	// if(getConfigurationManager()
	//	  ->getNode("/Mu2eGlobalsTable/SyncDemoConfig/SkipCFOandDTCConfigureSteps")
	//	  .getValue<bool>())
	// {
	//	__FE_COUT_INFO__ << "Skipping configure steps!" << __E__;
	//	return;
	// }

	// if(emulatorMode_)
	// {
	//	__FE_COUT__ << "Emulator DTC configuring... # of ROCs = " << rocs_.size()
	//		    << __E__;
	//	for(auto& roc : rocs_)
	//		roc.second->configure();
	//	return;
	// }

	// uint32_t dtcEventBuilderReg_DTCID = 0;
	// uint32_t dtcEventBuilderReg_Mode = 0;
	// uint32_t dtcEventBuilderReg_PartitionID = 0;
	// uint32_t dtcEventBuilderReg_MACIndex = 0;
	// // uint32_t dtcEventBuilderReg_DTCInfo = 0;

	// uint32_t dtcEventBuilderReg_NumBuff	     = 0;
	// uint32_t dtcEventBuilderReg_StartNode     = 0;
	// uint32_t dtcEventBuilderReg_NumNodes	     = 0;
	// // uint32_t dtcEventBuilderReg_Configuration = 0;

	// try
	// {
	//	dtcEventBuilderReg_DTCID =
	//	    getSelfNode().getNode("EventBuilderDTCID").getValue<uint32_t>();
	//	dtcEventBuilderReg_Mode =
	//	    getSelfNode().getNode("EventBuilderMode").getValue<uint32_t>();
	//	dtcEventBuilderReg_PartitionID =
	//	    getSelfNode().getNode("EventBuilderPartitionID").getValue<uint32_t>();
	//	dtcEventBuilderReg_MACIndex =
	//	    getSelfNode().getNode("EventBuilderMACIndex").getValue<uint32_t>();

	//	dtcEventBuilderReg_NumBuff =
	//	    getSelfNode().getNode("EventBuilderNumBuff").getValue<uint32_t>();
	//	dtcEventBuilderReg_StartNode =
	//	    getSelfNode().getNode("EventBuilderStartNode").getValue<uint32_t>();
	//	dtcEventBuilderReg_NumNodes =
	//	    getSelfNode().getNode("EventBuilderNumNodes").getValue<uint32_t>();

	//	__FE_COUTV__(dtcEventBuilderReg_DTCID);
	//	__FE_COUTV__(dtcEventBuilderReg_Mode);
	//	__FE_COUTV__(dtcEventBuilderReg_PartitionID);
	//	__FE_COUTV__(dtcEventBuilderReg_MACIndex);
	//	__FE_COUTV__(dtcEventBuilderReg_NumBuff);
	//	__FE_COUTV__(dtcEventBuilderReg_StartNode);
	//	__FE_COUTV__(dtcEventBuilderReg_NumNodes);

	//	// Register x9154 is #DTC ID [31-24] / EVB Mode [23-16]/ EVB Partition ID [15-8]/
	//	// EVB Local MAC Index [7-0]
	//	getDTC()->SetEVBInfo(dtcEventBuilderReg_DTCID,
	//		dtcEventBuilderReg_Mode,
	//		dtcEventBuilderReg_PartitionID,
	//		dtcEventBuilderReg_MACIndex);
	//	// dtcEventBuilderReg_DTCInfo =
	//	//     dtcEventBuilderReg_DTCID << 24 | dtcEventBuilderReg_Mode << 16 |
	//	//     dtcEventBuilderReg_PartitionID << 8 | dtcEventBuilderReg_MACIndex;
	//	// __FE_COUTV__(dtcEventBuilderReg_DTCInfo);
	//	// registerWrite(0x9154, dtcEventBuilderReg_DTCInfo);

	//	// Register x9158 is #Num EVB Buffers[22-16], EVB Start Node [14-8], Num Nodes
	//	// [6-0]
	//	getDTC()->SetEVBBufferInfo(dtcEventBuilderReg_NumBuff,
	//		dtcEventBuilderReg_StartNode,
	//		dtcEventBuilderReg_NumNodes);
	//	// dtcEventBuilderReg_Configuration = dtcEventBuilderReg_NumBuff << 16 |
	//	//				      dtcEventBuilderReg_StartNode << 8 |
	//	//				      dtcEventBuilderReg_NumNodes;
	//	// __FE_COUTV__(dtcEventBuilderReg_Configuration);
	//	// registerWrite(0x9158, dtcEventBuilderReg_Configuration);
	// }
	// catch(...)
	// {
	//	__FE_COUT_INFO__ << "Ignoring missing event building configuration values."
	//			 << __E__;
	// }
	// // end of the new code

	// __FE_COUT__ << "DTC configuring... # of ROCs = " << rocs_.size() << __E__;

	// // NOTE: otsdaq/xdaq has a soap reply timeout for state transitions.
	// // Therefore, break up configuration into several steps so as to reply before
	// // the time out As well, there is a specific order in which to configure the
	// // links in the chain of CFO->DTC0->DTC1->...DTCN

	// const int number_of_system_configs =
	//     -1;		      // if < 0, keep trying until links are OK.
	//			      // If > 0, go through configuration steps this many times

	// const int reset_fpga = 1;  // 1 = yes, 0 = no
	// // const bool config_clock		  = configure_clock_;  // 1 = yes, 0 = no
	// const bool config_jitter_attenuator = configure_clock_;  // 1 = yes, 0 = no
	// // const int	 reset_rx		  = 0;		       // 1 = yes, 0 = no

	// const int number_of_dtc_config_steps = 7;

	// const int max_number_of_tries = 3;  // max number to wait for links OK

	// int number_of_total_config_steps =
	//     number_of_system_configs * number_of_dtc_config_steps;

	// int config_step    = getIterationIndex();
	// int config_substep = getSubIterationIndex();

	// bool isLastTimeThroughConfigure = false;

	// if(number_of_system_configs > 0)
	// {
	//	if(config_step >= number_of_total_config_steps)	 // done, exit system config
	//		return;
	// }

	// // waiting for link loop
	// if(config_substep > 0 && config_substep < max_number_of_tries)
	// {  // wait a maximum of 30 seconds

	//	const int number_of_link_checks = 10;

	//	// int link_ok = 0;

	//	for(int i = 0; i < number_of_link_checks; i++)
	//	{
	//		if(checkLinkStatus() == 1)
	//		{
	//			// links OK,  continue with the rest of the configuration
	//			__FE_COUT__ << device_name_ << " Link Status is OK = 0x" << std::hex
	//				    << registerRead(0x9140) << std::dec << __E__;

	//			indicateIterationWork();
	//			turnOffLED();
	//			return;
	//		}
	//		else if(getCFOLinkStatus() == 0)
	//		{
	//			// in this case, links will never get to be OK, stop waiting for them

	//			__FE_COUT__ << device_name_ << " CFO Link Status is bad = 0x" << std::hex
	//				    << registerRead(0x9140) << std::dec << __E__;

	//			// usleep(500000 /*500ms*/);
	//			sleep(1);

	//			indicateIterationWork();
	//			turnOffLED();
	//			return;
	//		}
	//		else
	//		{
	//			// links still not OK, keep checking...

	//			__FE_COUT__ << "Waiting for DTC Link Status = 0x" << std::hex
	//				    << registerRead(0x9140) << std::dec << __E__;
	//			// usleep(500000 /*500ms*/);
	//			sleep(1);
	//		}
	//	}

	//	indicateSubIterationWork();
	//	return;
	// }
	// else if(config_substep > max_number_of_tries)
	// {
	//	// wait a maximum of 30 seconds, then stop waiting for them

	//	__FE_COUT__ << "Links still bad = 0x" << std::hex << registerRead(0x9140)
	//		    << std::dec << "... continue" << __E__;
	//	indicateIterationWork();
	//	turnOffLED();
	//	return;
	// }

	// turnOnLED();

	// if((config_step % number_of_dtc_config_steps) == 0)
	// {
	//	__FE_COUTV__(GetFirmwareVersion());
	//	if(reset_fpga == 1 && config_step < number_of_dtc_config_steps)
	//	{
	//		// only reset the FPGA the first time through
	//		__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_
	//				 << " Reset DTC " << __E__;

	//		DTCSoftReset();
	//	}

	//	// From Rick new code
	//	uint32_t dtcEventBuilderReg_DTCID	= 0;
	//	uint32_t dtcEventBuilderReg_Mode	= 0;
	//	uint32_t dtcEventBuilderReg_PartitionID = 0;
	//	uint32_t dtcEventBuilderReg_MACIndex	= 0;
	//	uint32_t dtcEventBuilderReg_DTCInfo	= 0;

	//	uint32_t dtcEventBuilderReg_NumBuff	  = 0;
	//	uint32_t dtcEventBuilderReg_StartNode	  = 0;
	//	uint32_t dtcEventBuilderReg_NumNodes	  = 0;
	//	uint32_t dtcEventBuilderReg_Configuration = 0;

	//	try
	//	{
	//		__FE_COUT__ << "Configuring DTC registers for the EVB" << rocs_.size()
	//			    << __E__;

	//		dtcEventBuilderReg_DTCID =
	//		    getSelfNode().getNode("EventBuilderDTCID").getValue<uint32_t>();
	//		dtcEventBuilderReg_Mode =
	//		    getSelfNode().getNode("EventBuilderMode").getValue<uint32_t>();
	//		dtcEventBuilderReg_PartitionID =
	//		    getSelfNode().getNode("EventBuilderPartitionID").getValue<uint32_t>();
	//		dtcEventBuilderReg_MACIndex =
	//		    getSelfNode().getNode("EventBuilderMACIndex").getValue<uint32_t>();

	//		dtcEventBuilderReg_NumBuff =
	//		    getSelfNode().getNode("EventBuilderNumBuff").getValue<uint32_t>();
	//		dtcEventBuilderReg_StartNode =
	//		    getSelfNode().getNode("EventBuilderStartNode").getValue<uint32_t>();
	//		dtcEventBuilderReg_NumNodes =
	//		    getSelfNode().getNode("EventBuilderNumNodes").getValue<uint32_t>();

	//		__FE_COUTV__(dtcEventBuilderReg_DTCID);	 // Doesn't work if I use uint8_t
	//		__FE_COUTV__(dtcEventBuilderReg_Mode);
	//		__FE_COUTV__(dtcEventBuilderReg_PartitionID);
	//		__FE_COUTV__(dtcEventBuilderReg_MACIndex);
	//		__FE_COUTV__(dtcEventBuilderReg_NumBuff);
	//		__FE_COUTV__(dtcEventBuilderReg_StartNode);
	//		__FE_COUTV__(dtcEventBuilderReg_NumNodes);

	//		// Register x9154 is #DTC ID [31-24] / EVB Mode [23-16]/ EVB Partition ID
	//		// [15-8]/ EVB Local MAC Index [7-0]
	//		dtcEventBuilderReg_DTCInfo =
	//		    dtcEventBuilderReg_DTCID << 24 | dtcEventBuilderReg_Mode << 16 |
	//		    dtcEventBuilderReg_PartitionID << 8 | dtcEventBuilderReg_MACIndex;
	//		__FE_COUTV__(dtcEventBuilderReg_DTCInfo);
	//		registerWrite(0x9154, dtcEventBuilderReg_DTCInfo);

	//		// Register x9158 is #Num EVB Buffers[22-16], EVB Start Node [14-8], Num Nodes
	//		// [6-0]
	//		dtcEventBuilderReg_Configuration = dtcEventBuilderReg_NumBuff << 16 |
	//						   dtcEventBuilderReg_StartNode << 8 |
	//						   dtcEventBuilderReg_NumNodes;
	//		__FE_COUTV__(dtcEventBuilderReg_Configuration);
	//		registerWrite(0x9158, dtcEventBuilderReg_Configuration);
	//	}
	//	catch(...)
	//	{
	//		__FE_COUT_INFO__ << "Ignoring missing event building configuration values."
	//				 << __E__;
	//	}
	//	// end of the new code
	// }
	// else if((config_step % number_of_dtc_config_steps) == 1)
	// {
	//	__FE_COUT_INFO__ << "Step" << config_step << ": " << device_name_
	//			 << "select/setup clock..." << __E__;

	//	// choose jitter attenuator input select (reg 0x9308, bits 5:4)
	//	//  0 is Upstream Control Link Rx Recovered Clock
	//	//  1 is RJ45 Upstream Clock
	//	//  2 is Timing Card Selectable (SFP+ or FPGA) Input Clock
	//	{
	//		uint32_t readData = registerRead(0x9308);
	//		uint32_t val	  = 0;
	//		try
	//		{
	//			val = getSelfNode()
	//				  .getNode("JitterAttenuatorInputSource")
	//				  .getValue<uint32_t>();
	//		}
	//		catch(...)
	//		{
	//			__FE_COUT__ << "Defaulting Jitter Attenuator Input Source to val = "
	//				    << val << __E__;
	//		}
	//		readData &= ~(3 << 4);	     // clear the two bits
	//		readData &= ~(1);	     // ensure unreset of jitter attenuator
	//		readData |= (val & 3) << 4;  // set the two bits to selected value

	//		registerWrite(0x9308, readData);
	//		__FE_COUT__
	//		    << "Jitter Attenuator Input Select: " << val << " ==> "
	//		    << (val == 0
	//			    ? "Upstream Control Link Rx Recovered Clock"
	//			    : (val == 1
	//				   ? "RJ45 Upstream Clock"
	//				   : "Timing Card Selectable (SFP+ or FPGA) Input Clock"))
	//		    << __E__;
	//	}
	// }
	// else if((config_step % number_of_dtc_config_steps) == 2)
	// {
	//	// configure Jitter Attenuator to recover clock
	//	if((config_jitter_attenuator == 1 || emulate_cfo_ == 1) &&
	//	   config_step < number_of_dtc_config_steps)
	//	{
	//		__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_
	//				       << " configure Jitter Attenuator..." << __E__;

	//		// It's needed only after a powercycle
	//		configureJitterAttenuator();

	//		usleep(500000 /*500ms*/);
	//		sleep(1);
	//	}
	//	else
	//	{
	//		__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_
	//				       << " do NOT configure Jitter Attenuator..." << __E__;
	//	}
	// }
	// else if((config_step % number_of_dtc_config_steps) == 3)
	// {
	//	if(emulate_cfo_ == 1)
	//	{
	//		__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_
	//				       << " enable CFO emulation and internal clock" << __E__;

	//		int dataToWrite = 0x40808404;
	//		registerWrite(0x9100, dataToWrite);  // This disable retransmission + set the
	//						     // CFO in emulation mode

	//		// Micol thinks this two lines below are not needed
	//		//__FE_COUT__ << ".......CFO emulation: time between data requests" << __E__;
	//		// registerWrite(0x91a8, 0x4e20);
	//	}
	//	else
	//	{
	//		int dataInReg = registerRead(0x9100);
	//		int dataToWrite =
	//		    dataInReg &
	//		    0xbfff7fff;	 // bit 30 = CFO emulation enable; bit 15 CFO emulation mode
	//		registerWrite(0x9100, dataToWrite);
	//	}
	// }
	// else if((config_step % number_of_dtc_config_steps) == 4) {}
	// else if((config_step % number_of_dtc_config_steps) == 5)
	// {
	//	__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_
	//			       << " enable markers, Tx, Rx" << __E__;

	//	// enable markers, tx and rx

	//	int data_to_write = (roc_mask_ << 8) | roc_mask_;
	//	__FE_COUT__ << "CFO enable markers - enabled ROC links 0x" << std::hex
	//		    << data_to_write << std::dec << __E__;
	//	registerWrite(0x91f8, data_to_write);

	//	data_to_write = 0x4040 | (roc_mask_ << 8) | roc_mask_;
	//	__FE_COUT__ << "DTC enable tx and rx - CFO and enabled ROC links 0x" << std::hex
	//		    << data_to_write << std::dec << __E__;
	//	registerWrite(0x9114, data_to_write);

	//	data_to_write = 0x00014141;  // DMA timeout from chants.
	//	__FE_COUT__ << "set DMA timeout" << std::hex << data_to_write << std::dec
	//		    << __E__;
	//	registerWrite(0x9144, data_to_write);

	//	// put DTC CFO link output into loopback mode
	//	__FE_COUT__ << "DTC set CFO link output loopback mode ENABLE" << __E__;

	//	__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_ << " configure ROCs"
	//			       << __E__;

	//	bool doConfigureROCs = false;
	//	try
	//	{
	//		doConfigureROCs = Configurable::getSelfNode()
	//				      .getNode("EnableROCConfigureStep")
	//				      .getValue<bool>();
	//	}
	//	catch(...)
	//	{
	//	}  // ignore missing field
	//	if(doConfigureROCs)
	//		for(auto& roc : rocs_)
	//			roc.second->configure();

	//	// usleep(500000 /*500ms*/);
	//	sleep(1);
	// }
	// else if((config_step % number_of_dtc_config_steps) == 6)
	// {
	//	if(emulate_cfo_ == 1)
	//	{
	//		__FE_COUT_INFO__ << "Step " << config_step
	//				       << ": CFO emulation enable Event start characters "
	//					  "and event window interval"
	//				       << __E__;

	//		__FE_COUT__ << "CFO emulation:	set Event Window interval" << __E__;
	//		registerWrite(0x91f0, 0x00000000);  // for NO markers, write these

	//		__FE_COUT__ << "CFO emulation:	set 40MHz marker interval" << __E__;
	//		registerWrite(0x91f4, 0x00000000);  // for NO markers, write these

	//		__FE_COUT__ << "CFO emulation:	set heartbeat interval " << __E__;
	//	}
	//	__FE_COUT_INFO__ << "Step " << config_step << ": " << device_name_ << " configured"
	//			       << __E__;

	//	__FE_COUTV__(getIterationIndex());
	//	__FE_COUTV__(getSubIterationIndex());

	//	if(checkLinkStatus() == 1)
	//	{
	//		__FE_COUT_INFO__ << device_name_ << " links OK 0x" << std::hex
	//					    << registerRead(0x9140) << std::dec << __E__;

	//		// usleep(500000 ); //500ms/
	//		sleep(1);
	//		turnOffLED();

	//		if(number_of_system_configs < 0)
	//		{
	//			isLastTimeThroughConfigure = true;
	//			// do a final DTC Reset
	//			//__FE_COUT_INFO__ << "Last step in configuration; doing DTCSoftReset" << __E__;
	//			// DTCSoftReset();
	//		}
	//	}
	//	else if(config_step > max_number_of_tries)
	//	{
	//		isLastTimeThroughConfigure = true;
	//		__FE_COUT_INFO__ << device_name_ << " after " << max_number_of_tries
	//					    << " tries, links not OK 0x" << std::hex
	//					    << registerRead(0x9140) << std::dec << __E__;
	//	}
	//	else
	//	{
	//		__FE_COUT_INFO__ << device_name_ << " links not OK 0x" << std::hex
	//					    << registerRead(0x9140) << std::dec << __E__;
	//	}

	//	__FE_COUTV__(isLastTimeThroughConfigure);
	//	if(isLastTimeThroughConfigure)
	//	{
	//		sleep(2);
	//		// write anything to reset
	//		// 0x93c8 is RX CDR Unlock counter (32-bit)
	//		__FE_COUT_INFO__ << "LAST STEP!! Reset Loss-of-Lock Counter() on DTC" << __E__;

	//		registerWrite(0x93c8, 0);

	//		// Registers to set the EVB
	//		try
	//		{
	//			__FE_COUT__ << "Configuring DTC registers for the EVB" << rocs_.size()
	//				    << __E__;
	//			// These registers are needed for the EVB, but I need to check their
	//			// meaning
	//			registerWrite(0x9100, 0x800404);
	//			registerWrite(0x92c0, 0x0);
	//			registerWrite(0x9114, 0xc1c1);
	//			registerWrite(0x96C8, 0x555555D5);
	//			registerWrite(0x96CC, 0x78555555);
	//		}
	//		catch(...)
	//		{
	//			__FE_COUT_INFO__
	//			    << "Ignoring missing event building DTC registers values." << __E__;
	//		}
	//		// end of the new code

	//		return;	 // links OK, kick out of configure OR link tries complete
	//	}
	// }

	// readStatus();	     // spit out link status at every step

	// indicateIterationWork();  // otherwise, tell state machine to stay in configure
	//			     // state ("come back to me")

	// turnOffLED();

	// return;
}  // end configure()
catch(const std::runtime_error& e)
{
	__FE_SS__ << "Error caught: " << e.what() << __E__;
	__FE_SS_THROW__;
}
catch(const std::exception& e)
{
	__FE_SS__ << "Error caught: " << e.what() << __E__;
	__FE_SS_THROW__;
}
catch(...)
{
	__FE_SS__ << "Unknown error caught. Check the printouts!" << __E__;
	try
	{
		throw;
	}  //one more try to printout extra info
	catch(const std::exception& e)
	{
		ss << "Exception message: " << e.what();
	}
	catch(...)
	{
	}
	__FE_SS_THROW__;
}

void DTCFrontEndInterface::configureCommon(void)
{
	__FE_COUT_INFO__ << "configureCommon()" << __E__;

	getDTC()->SoftReset();
	getDTC()->ReleaseAllBuffers(DTC_DMA_Engine_DCS);

	// setup ROCs and check if any ROCs should be DTC-hardware emulated ROCs
	{
		//enable ROC links (do not forget CFO link is off in HW dev mode)
		__FE_COUT__ << "Enabling/Disabling DTC links with ROC mask = " << roc_mask_
		            << " and emulated mask = " << roc_emulated_mask_ << __E__;

		//disable all ROCs by default
		std::string rocSetupString;
		for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		{
			bool enabled  = ((roc_mask_ >> i) & 1);
			bool emulated = ((roc_emulated_mask_ >> i) & 1);
			__FE_COUT__ << "roc[" << i << "] enabled " << enabled << " emulated "
			            << emulated << __E__;

			if(!enabled)
				rocSetupString = SetupROCs(
				    DTCLib::DTC_Link_ID(i),  //DTCLib::DTC_Link_ID rocLinkIndex,
				    0,
				    1,
				    0,  //bool rocRxTxEnable, bool rocTimingEnable, bool rocEmulationEnable,
				    DTCLib::DTC_ROC_Emulation_Type(
				        0 /* 0: Internal, 1: Fiber-Loopback, 2: External */),  // DTCLib::DTC_ROC_Emulation_Type rocEmulationType,
				    0  // uint32_t size
				);
			else if(enabled && !emulated)
			{
				bool clockMakersEnabled = false;  // TODO
				if(getCFOandDTCRegisters()->isCRVDTCDesignFlavour())
				{
					__FE_COUT__ << "enable punched clock on CRV DTC" << __E__;
					clockMakersEnabled =
					    false;  // clock markers are always off for the CRV
				}
				rocSetupString = SetupROCs(
				    DTCLib::DTC_Link_ID(i),  //DTCLib::DTC_Link_ID rocLinkIndex,
				    1,
				    clockMakersEnabled,
				    0,  //bool rocRxTxEnable, bool rocTimingEnable, bool rocEmulationEnable,
				    DTCLib::DTC_ROC_Emulation_Type(
				        0 /* 0: Internal, 1: Fiber-Loopback, 2: External */),  // DTCLib::DTC_ROC_Emulation_Type rocEmulationType,
				    0  // uint32_t size
				);
			}
			else  //enabled and emulated
				rocSetupString = SetupROCs(
				    DTCLib::DTC_Link_ID(i),  //DTCLib::DTC_Link_ID rocLinkIndex,
				    1,
				    1,
				    1,  //bool rocRxTxEnable, bool rocTimingEnable, bool rocEmulationEnable,
				    DTCLib::DTC_ROC_Emulation_Type(
				        0 /* 0: Internal, 1: Fiber-Loopback, 2: External */),  // DTCLib::DTC_ROC_Emulation_Type rocEmulationType,
				    16  // uint32_t size
				);
		}

		__FE_COUT__ << "ROC Setup:\n" << rocSetupString << __E__;
	}  // end check if any ROCs should be DTC-hardware emulated ROCs

	// getDTC()->EnableCFOEmulation(); // this will enable sending requests, so do it later after configuring event
	getDTC()->EnableDCSReception();

	// If this is a CRV ROC, enable the punched clock by default
	if(getCFOandDTCRegisters()->isCRVDTCDesignFlavour())
	{
		__FE_COUT__ << "enable punched clock on CRV DTC" << __E__;
		getDTC()->SetPunchEnable();
	}

	// set the DTC ID, "data in this field are passed to the DTC ID field
	// of the Event Header in built events." from docdb 4097
	try
	{
		getDTC()->DisableLink(DTCLib::DTC_Link_EVB);

		uint32_t dtcEventBuilderReg_DTCID =
		    getSelfNode().getNode("EventBuilderDTCID").getValue<uint32_t>();
		uint32_t dtcEventBuilderReg_Mode =
		    getSelfNode().getNode("EventBuilderMode").getValue<uint32_t>();
		uint32_t dtcEventBuilderReg_PartitionID =
		    getSelfNode().getNode("EventBuilderPartitionID").getValue<uint32_t>();
		uint32_t dtcEventBuilderReg_MACIndex =
		    getSelfNode().getNode("EventBuilderMACIndex").getValue<uint32_t>();
		__FE_COUTV__(dtcEventBuilderReg_DTCID);
		__FE_COUTV__(dtcEventBuilderReg_Mode);
		__FE_COUTV__(dtcEventBuilderReg_PartitionID);
		__FE_COUTV__(dtcEventBuilderReg_MACIndex);

		// Register x9154 is #DTC ID [31-24] / EVB Mode [23-16]/ EVB Partition ID [15-8]/
		// EVB Local MAC Index [7-0]
		getDTC()->SetEVBInfo(dtcEventBuilderReg_DTCID,
		                     dtcEventBuilderReg_Mode,
		                     dtcEventBuilderReg_PartitionID,
		                     dtcEventBuilderReg_MACIndex);
	}
	catch(...)
	{
		__FE_COUT_INFO__ << "Ignoring missing event building configuration values."
		                 << __E__;
	}

	//in 13-Oct-2023 tests with Rick, reseting the serdes PLL brought the ROC tx back up
	// for(size_t i=0;i<DTCLib::DTC_PLLs.size();++i)
	//	getDTC()->ResetSERDESPLL(DTCLib::DTC_PLLs[i]);

	// getDTC()->ResetSERDESRX(DTCLib::DTC_Link_ID::DTC_Link_ALL);
	// getDTC()->ResetSERDESTX(DTCLib::DTC_Link_ID::DTC_Link_ALL);

	getDTC()->SoftReset();  // soft reset to clear lock counters

	//at this point should have stable ROC links, and be ready for DCS-based configure of ROCs:
	//------------------------------ ROCs //------------------------------
	bool doConfigureROCs = false;
	try
	{
		doConfigureROCs = Configurable::getSelfNode()
		                      .getNode("EnableROCConfigureStep")
		                      .getValue<bool>();
	}
	catch(...)
	{
	}  // ignore missing field

	if(doConfigureROCs)
	{
		for(auto& roc : rocs_)
		{
			// make sure the roc link is ready before configuring
			if(!getDTC()->WaitForLinkReady(
			       roc.second->getLinkID(), 1000 /*us*/, 2.0 /*seconds*/))
			{
				__FE_SS__ << "ROC " << roc.first << " on link " << roc.second->getLinkID()
				          << " was not ready after 2s. Aborting ROC configuration.";
				__FE_SS_THROW__;
			}
			roc.second->checkExpectedFirmwareVersion();
			recordROCFirmwareVersion(roc.first, *roc.second);
			roc.second->configure();
		}  //end roc configure loop
	}

	bool EnableSoftwareDataRequestMode = false;  //default to auto-gen DRP
	try
	{
		EnableSoftwareDataRequestMode =
		    getSelfNode().getNode("EnableSoftwareDataRequestMode").getValue<bool>();
	}
	catch(...)
	{
		;
	}  //ignore exceptions;
	if(EnableSoftwareDataRequestMode)
	{
		__FE_COUT__ << "Enabling Software Data Request Mode..." << __E__;
		getDTC()->EnableSoftwareDRP();
	}
	else
	{
		__FE_COUT__ << "Enabling Auto-generation of Data Requests..." << __E__;
		getDTC()->DisableSoftwareDRP();
	}
}

//==============================================================================
void DTCFrontEndInterface::configureHardwareDevMode(void)
{
	__FE_COUT_INFO__ << "configureHardwareDevMode()" << __E__;

	//Steps:
	//	- disable CFO
	//	- setup JA
	//	- setup ROCs
	//	- Soft Reset
	//	- enable CFO emulation and DCS
	//	- configure ROCs

	getDTC()->DisableCFOEmulation();
	getDTC()->SetCFOEmulationMode();  //turn on DTC emulation (ignores any real CFO)
	getDTC()->DisableLink(DTCLib::DTC_Link_CFO);

	//During debug session on 14-Nov-2023, realized JA config breaks ROC link CDR lock
	//	So solution:
	//		- only configure JA one time ever after cold start
	//		- from then on, do not touch JA
	if(configure_clock_)
	{
		uint32_t select = 0;
		try
		{
			select =
			    getSelfNode().getNode("JitterAttenuatorInputSource").getValue<uint32_t>();
		}
		catch(...)
		{
			__FE_COUT__ << "Defaulting Jitter Attenuator Input Source to select = "
			            << select << __E__;
		}

		__FE_COUTV__(select);
		//For DTC - 0 ==> CFO Control Link
		//For DTC - 1 ==> RTF copper clock
		//For DTC - 2 ==> FPGA FMC
		getDTC()->SetJitterAttenuatorSelect(
		    select,
		    true /* alsoResetJA */);  // this call should first check if JA is already locked, JA only needs to be set after a cold start or if input clock changes
	}
	else
		__FE_COUT_INFO__ << "Skipping configure clock." << __E__;

	configureCommon();

	bool EnableSoftwareDataRequestMode = false;  //default to auto-gen DRP
	try
	{
		EnableSoftwareDataRequestMode =
		    getSelfNode().getNode("EnableSoftwareDataRequestMode").getValue<bool>();
	}
	catch(...)
	{
		;
	}  //ignore exceptions;

	//enable CFO emulator
	emulate_cfo_ = true;
	SetupCFOInterface(0,                                //int forceCFOedge,
	                  emulate_cfo_,                     //bool useCFOemulator,
	                  false,                            //bool alsoSetupJA,
	                  true,                             //bool cfoRxTxEnable,
	                  !EnableSoftwareDataRequestMode);  //bool enableAutogenDRP);
}  // end configureHardwareDevMode()

//==============================================================================
void DTCFrontEndInterface::configureEventBuildingMode(int step)
{
	if(emulate_cfo_)
	{
		__FE_SS__ << "There is no CFO! Event Building Mode is invalid." << __E__;
		__SS_THROW__;
	}

	if(step == -1)
	{
		// Whose turn: DTCs in the CFO's subsystem configure with the CFO (subsystem-iteration
		// 0); DTCs in a subsystem without a CFO wait one subsystem-iteration for the CFO
		// subsystem to bring up the timing chain. Standalone runs immediately.
		if(configSubsystemIterationTurn_ == (unsigned int)-1)
		{
			configSubsystemIterationTurn_ =
			    subsystemHasCFO()
			        ? CFOandDTCCoreVInterface::CONFIG_SUBSYSTEM_ITERATION_CFO_SUBSYSTEM
			        : CFOandDTCCoreVInterface::
			              CONFIG_SUBSYSTEM_ITERATION_DETECTOR_SUBSYSTEM;
			__FE_COUT__ << "DTC configures in subsystem-iteration "
			            << configSubsystemIterationTurn_
			            << (configSubsystemIterationTurn_ ==
			                        CFOandDTCCoreVInterface::
			                            CONFIG_SUBSYSTEM_ITERATION_CFO_SUBSYSTEM
			                    ? " (CFO in this subsystem)"
			                    : " (no CFO in this subsystem)")
			            << __E__;
		}
		if(!isMyConfigureSubsystemIteration(configSubsystemIterationTurn_))
		{
			__FE_COUT__ << "Waiting for the CFO subsystem to finish its configure pass "
			               "(subsystem-iteration "
			            << getSubsystemIterationIndexString() << ", my turn is "
			            << configSubsystemIterationTurn_ << ")..." << __E__;
			indicateSubsystemIterationWork();
			return;
		}
		step = configPhase();
	}

	__FE_COUT_INFO__ << "configureEventBuildingMode() phase=" << step
	                 << " (subsystem-iteration " << getSubsystemIterationIndexString()
	                 << ", iteration " << getIterationIndex() << ")" << __E__;

	const bool hasRealROCs = has_real_roc_flow_;
	__FE_COUT__ << "DTC " << getInterfaceUID() << " classified as '"
	            << (hasRealROCs ? "w/ real ROCs" : "w/o real ROCs") << "' ("
	            << real_roc_flow_reason_ << ")" << __E__;
	const int myClockPhase =
	    hasRealROCs ? CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_CLOCKS_B
	                : CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_CLOCKS_A;

	if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_CLOCKS_A ||
	   step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_CLOCKS_B)
	{
		if(step == myClockPhase)
		{
			// This is our Phase 1 iteration — establish clocks
			if(timing_chain_first_substep_ == -1)
				timing_chain_first_substep_ = getSubIterationIndex();

			configureForTimingChain();
		}
		else
			__FE_COUT__ << "Idle — waiting for "
			            << (hasRealROCs ? "Phase 1a (DTCs w/o real ROCs)"
			                            : "Phase 1b (DTCs w/ real ROCs)")
			            << " to complete." << __E__;

		indicateIterationWork();
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_TIMING_CHAIN_ENABLE)
	{
		// Phase 2a: enable DTC CFO link so CDR lock can be checked at Phase 2b
		getDTC()->EnableLink(DTCLib::DTC_Link_CFO);

		if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
		{
			// enable CFO-RTF offset control (0x9100 bit 6) so measured RTF position updates
			//	(the register map names bit 6 "Do Force External CFO Sample Edge")
			getDTC()->SetDoForceExternalCFOSampleEdge(true);
			__FE_COUT__
			    << "Phase 2a — enabled CFO link and CFO-RTF Offset Control on DTC."
			    << __E__;
		}
		else
			__FE_COUT__ << "Phase 2a — enabled CFO link on DTC." << __E__;

		indicateIterationWork();
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_TIMING_CHAIN_CHECK)
	{
		// Phase 2b: DTC self-check — verify CFO CDR lock
		bool cfoCDRLocked =
		    getDTC()->ReadSERDESRXCDRLock(DTCLib::DTC_Link_ID::DTC_Link_CFO);
		__FE_COUT__ << "Phase 2b — CFO CDR lock self-check: "
		            << (cfoCDRLocked ? "LOCKED" : "NOT LOCKED") << __E__;
		if(!cfoCDRLocked)
		{
			__FE_SS__ << "DTC " << getInterfaceUID()
			          << " CFO CDR lock not achieved during Phase 2b — Timing Chain: CDR "
			             "Check.";
			__FE_SS_THROW__;
		}
		timing_chain_first_substep_ = -1;
		indicateIterationWork();
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_CFO_EDGE_FIX)
	{
		__FE_COUT__ << "Idle while CFO fixes edges..." << __E__;
		indicateIterationWork();
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_A ||
	        step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_B ||
	        step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_C ||
	        step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_D)
	{
		bool doEdgeFix =
		    (operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
		     operatingMode_ ==
		         CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC);
		bool doSync = (operatingMode_ ==
		               CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC);

		if((step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_A ||
		    step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_B) &&
		   !doEdgeFix)
		{
			__FE_COUT__ << "Edge fix phase idle." << __E__;
		}
		else if((step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_C ||
		         step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_D) &&
		        !doSync)
		{
			__FE_COUT__ << "RTF offset phase idle (no 40 MHz sync)." << __E__;
		}
		else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_A ||
		        step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_B)
		{
			// Phase 3a/3b: Edge fix — split by DTC type
			bool myEdgePhase =
			    (step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_A &&
			     !hasRealROCs) ||
			    (step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_B &&
			     hasRealROCs);

			if(!myEdgePhase)
			{
				__FE_COUT__ << "Idle — waiting for "
				            << (hasRealROCs ? "Phase 3a (no-ROC DTCs)"
				                            : "Phase 3b (ROC DTCs)")
				            << " to fix CFO clock edge." << __E__;
			}
			else
			{
				if(timing_chain_first_substep_ == -1)
					timing_chain_first_substep_ = getSubIterationIndex();

				int subStep = getSubIterationIndex() - timing_chain_first_substep_;
				__FE_COUT_INFO__ << "Phase 3 edge fix, sub-step=" << subStep << __E__;

				auto dtc = getDTC();

				if(subStep == 0)
				{
					// clear JA counters that SoftReset does not reset
					dtc->ClearRXCDRUnlockCount(DTCLib::DTC_Link_CFO);
					dtc->ClearJitterAttenuatorUnlockCount();
					dtc->ClearJitterAttenuatorRecoveredClockLOSCount();
					dtc->ClearJitterAttenuatorExternalClockLOSCount();
					dtc->SoftReset();

					uint32_t markers = dtc->ReadCFOTXClockMarkerCountLink6();
					__FE_COUT__ << "CFO Rx Clock Markers = " << markers << __E__;
					if(markers > 1000)
					{
						indicateSubIterationWork();
					}
					else
					{
						sleep(1);
						markers = dtc->ReadCFOTXClockMarkerCountLink6();
						if(markers > 1000)
						{
							indicateSubIterationWork();
						}
						else
						{
							sleep(1);
							markers = dtc->ReadCFOTXClockMarkerCountLink6();
							if(markers > 1000)
							{
								indicateSubIterationWork();
							}
							else
							{
								__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
								          << (hasRealROCs ? "3b" : "3a") << " ["
								          << real_roc_flow_reason_ << "]"
								          << " edge fix FAILED:"
								          << " Fewer than the required CFO Clock Markers "
								             "arrived."
								          << " Waiting for more than 1000 clock markers, "
								          << markers << " clock markers received"
								          << " after 3s wait.";
								__FE_SS_THROW__;
							}
						}
					}
				}
				else if(subStep == 1 || subStep == 3)
				{
					bool isRetry = (subStep == 3);

					uint32_t cfoErr    = dtc->ReadCFOLinkErrorRegister();
					bool     txMarkers = dtc->ReadCFOEventStartMarkerTxError(cfoErr) ||
					                     dtc->ReadCFOClockMarkerTxError(cfoErr);
					bool     rxToTx    = dtc->ReadCFORxToTxDataCorruptionError(cfoErr);

					uint32_t cdcDiag        = dtc->ReadCFOCDCDiag();
					uint32_t parityMismatch = (cdcDiag >> 16) & 0xFFFF;
					uint32_t batchSlip      = cdcDiag & 0xFFFF;

					bool needsFlip = txMarkers || rxToTx || parityMismatch || batchSlip;

					if(needsFlip)
					{
						if(isRetry)
						{
							__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
							          << (hasRealROCs ? "3b" : "3a") << " ["
							          << real_roc_flow_reason_ << "]"
							          << " edge fix FAILED after 2 attempts."
							          << " TxMarkers=" << txMarkers
							          << " Rx-to-Tx=" << rxToTx
							          << " Parity=" << parityMismatch
							          << " BatchSlip=" << batchSlip << "\n"
							          << getCFORTFSettingsStatusAndErrors();
							__FE_SS_THROW__;
						}

						int newEdge = dtc->ToggleExternalCFOSampleEdge();
						usleep(100000);  // let the RTF clock histogram saturate
						dtc->SoftReset();
						__FE_COUT_INFO__ << "Toggled CFO clock edge to "
						                 << (newEdge ? "negedge" : "posedge")
						                 << " and issued SoftReset." << __E__;
						indicateSubIterationWork();
					}
					else
					{
						uint32_t cdrUnlock =
						    dtc->ReadRXCDRUnlockCount(DTCLib::DTC_Link_CFO);
						uint32_t jaUnlock = dtc->ReadJitterAttenuatorUnlockCount();
						uint32_t jaRecLOS =
						    dtc->ReadJitterAttenuatorRecoveredClockLOSCount();
						uint32_t jaExtLOS =
						    dtc->ReadJitterAttenuatorExternalClockLOSCount();

						if(cdrUnlock || jaUnlock || jaRecLOS || jaExtLOS)
						{
							__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
							          << (hasRealROCs ? "3b" : "3a") << " ["
							          << real_roc_flow_reason_ << "]"
							          << " edge fix PASSED but JA input clock"
							          << " instability detected."
							          << " CDR=" << cdrUnlock << " JA=" << jaUnlock
							          << " JA-Rec=" << jaRecLOS << " JA-Ext=" << jaExtLOS;
							__FE_SS_THROW__;
						}

						__FE_COUT_INFO__
						    << "No CFO interface errors — clock edge is correct."
						    << __E__;
					}
				}
				else if(subStep == 2)
				{
					dtc->SoftReset();  // clear transient counters from edge flip

					uint32_t markers = dtc->ReadCFOTXClockMarkerCountLink6();
					__FE_COUT__ << "CFO Rx Clock Markers = " << markers << __E__;
					if(markers > 1000)
					{
						indicateSubIterationWork();
					}
					else
					{
						sleep(1);
						markers = dtc->ReadCFOTXClockMarkerCountLink6();
						if(markers > 1000)
						{
							indicateSubIterationWork();
						}
						else
						{
							sleep(1);
							markers = dtc->ReadCFOTXClockMarkerCountLink6();
							if(markers > 1000)
							{
								indicateSubIterationWork();
							}
							else
							{
								__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
								          << (hasRealROCs ? "3b" : "3a") << " ["
								          << real_roc_flow_reason_ << "]"
								          << " edge fix FAILED:"
								          << " CFO Rx Clock Markers <= 1000 (" << markers
								          << ") after edge toggle + 3s wait.";
								__FE_SS_THROW__;
							}
						}
					}
				}
			}
		}
		else  // SYNC_C or SYNC_D — RTF Marker Offset + verify, split by DTC type
		{
			bool myOffsetPhase =
			    (step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_C &&
			     !hasRealROCs) ||
			    (step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_D &&
			     hasRealROCs);

			if(!myOffsetPhase)
			{
				__FE_COUT__ << "Idle — waiting for "
				            << (hasRealROCs ? "Phase 3c (no-ROC DTCs)"
				                            : "Phase 3d (ROC DTCs)")
				            << " to apply RTF marker offset." << __E__;
			}
			else
			{
				if(timing_chain_first_substep_ == -1)
					timing_chain_first_substep_ = getSubIterationIndex();

				int subStep = getSubIterationIndex() - timing_chain_first_substep_;
				__FE_COUT_INFO__ << "Phase 3 RTF Marker Offset, sub-step=" << subStep
				                 << __E__;

				auto dtc = getDTC();

				if(subStep == 0)
				{
					rtfPhaseEdgeRetried_ = false;
					rtfPhaseEdgeRetryDetail_.clear();

					// clear JA counters that SoftReset does not reset
					dtc->ClearRXCDRUnlockCount(DTCLib::DTC_Link_CFO);
					dtc->ClearJitterAttenuatorUnlockCount();
					dtc->ClearJitterAttenuatorRecoveredClockLOSCount();
					dtc->ClearJitterAttenuatorExternalClockLOSCount();

					indicateSubIterationWork();
				}
				else if(subStep <= 4)
				{
					uint32_t cfoErrSub0  = dtc->ReadCFOLinkErrorRegister();
					int      measuredPos = dtc->ReadCFOMeasuredMarkerPosition(cfoErrSub0);
					int      impliedPos  = dtc->ReadCFOImpliedMarkerOffset(cfoErrSub0);

					uint32_t rtfHist   = dtc->ReadRTFHistIdelay();
					bool     saturated = (rtfHist >> 10) & 1;
					uint32_t satBin    = (rtfHist >> 7) & 0x7;

					if(!saturated && subStep < 4)
					{
						__FE_COUT__
						    << "RTF histogram not yet saturated (subStep=" << subStep
						    << ", markerPos=" << measuredPos << ", satBin=" << satBin
						    << "); waiting 100ms..." << __E__;
						usleep(100000);
						indicateSubIterationWork();
					}
					else if(!saturated || measuredPos > 4)
					{
						__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
						          << (hasRealROCs ? "3d" : "3c") << " ["
						          << real_roc_flow_reason_ << "]"
						          << " RTF offset FAILED:"
						          << " CFO Marker Pos invalid (markerPos=" << measuredPos
						          << ", saturated=" << saturated << ", satBin=" << satBin
						          << "); cannot apply offset."
						          << " (Phase " << (hasRealROCs ? "3b" : "3a")
						          << " edge fix passed)";
						__FE_SS_THROW__;
					}
					else
					{
						dtc->SetCFOSamplePermanentOffset(impliedPos);
						int readback = dtc->ReadCFOSamplePermanentOffset();
						__FE_COUT_INFO__
						    << "RTF Marker Offset: CFO Marker Pos=" << measuredPos
						    << " => Perm Offset=" << impliedPos
						    << " (readback=" << readback << ", saturated=" << saturated
						    << ", satBin=" << satBin << ")." << __E__;

						usleep(100000);
						dtc->SoftReset();
						__FE_COUT__ << "SoftReset issued after marker offset apply."
						            << __E__;
						indicateSubIterationWork();
					}
				}
				else
				{
					uint32_t markers = dtc->ReadCFOTXClockMarkerCountLink6();
					uint32_t ewmCount =
					    dtc->ReadTXEventWindowMarkerCount(DTCLib::DTC_Link_CFO);
					uint32_t hbCount =
					    dtc->ReadTXHeartbeatPacketCount(DTCLib::DTC_Link_CFO);
					__FE_COUT__ << "CFO Rx Clock Markers = " << markers
					            << ", Event Markers = " << ewmCount
					            << ", Heartbeat Packets = " << hbCount << __E__;

					if(markers <= 1000)
					{
						if(subStep >= 12)
						{
							__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
							          << (hasRealROCs ? "3d" : "3c") << " ["
							          << real_roc_flow_reason_ << "]"
							          << " RTF offset FAILED:"
							          << " CFO Rx Clock Markers <= 1000 (" << markers
							          << ") after RTF offset apply + wait."
							          << " (Phase " << (hasRealROCs ? "3b" : "3a")
							          << " edge fix passed)";
							__FE_SS_THROW__;
						}
						sleep(1);
						indicateSubIterationWork();
					}
					else
					{
						uint32_t cfoErr    = dtc->ReadCFOLinkErrorRegister();
						bool     rtfPhase  = dtc->ReadCFORTF40MHzPhaseShiftError(cfoErr);
						bool     rtfMarker = dtc->ReadCFOIllegalMarkerTimingError(cfoErr);
						bool otherFlags = dtc->ReadCFOEventStartMarkerTxError(cfoErr) ||
						                  dtc->ReadCFOClockMarkerTxError(cfoErr) ||
						                  dtc->ReadCFORxToTxDataCorruptionError(cfoErr);

						uint32_t evtStartErr =
						    dtc->ReadRXCFOLinkEventStartCharacterErrorCount();
						uint32_t clk40Err  = dtc->ReadRXCFOLink40MHzCharacterErrorCount();
						uint32_t cdcDiag   = dtc->ReadCFOCDCDiag();
						uint32_t parity    = (cdcDiag >> 16) & 0xFFFF;
						uint32_t batchSlip = cdcDiag & 0xFFFF;

						bool hasRTFCounterErrors =
						    evtStartErr || clk40Err || parity || batchSlip;

						bool rtfEdgeRetryEligible = (rtfPhase || rtfMarker) &&
						                            !otherFlags && !hasRTFCounterErrors;

						if(rtfEdgeRetryEligible && !rtfPhaseEdgeRetried_)
						{
							__FE_COUT_INFO__
							    << "RTFPhase/RTFMarker error only — pre-flip status:\n"
							    << getCFORTFSettingsStatusAndErrors() << __E__;

							int newEdge = dtc->ToggleRTFPunchedClockEdge();
							dtc->SoftReset();
							usleep(100000);

							uint32_t cfoErr2 = dtc->ReadCFOLinkErrorRegister();
							int      measuredPos2 =
							    dtc->ReadCFOMeasuredMarkerPosition(cfoErr2);
							int newOffset = dtc->ReadCFOImpliedMarkerOffset(cfoErr2);

							uint32_t rtfHist2   = dtc->ReadRTFHistIdelay();
							bool     saturated2 = (rtfHist2 >> 10) & 1;
							uint32_t satBin2    = (rtfHist2 >> 7) & 0x7;
							if(!saturated2 || measuredPos2 > 4)
							{
								__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
								          << (hasRealROCs ? "3d" : "3c") << " ["
								          << real_roc_flow_reason_ << "]"
								          << " RTF offset recalc FAILED after edge-flip:"
								          << " CFO Marker Pos invalid (markerPos="
								          << measuredPos2 << ", saturated=" << saturated2
								          << ", satBin=" << satBin2 << ").";
								__FE_SS_THROW__;
							}
							dtc->SetCFOSamplePermanentOffset(newOffset);
							int newReadback = dtc->ReadCFOSamplePermanentOffset();
							__FE_COUT_INFO__
							    << "Post-edge-flip RTF Marker Offset: CFO Marker Pos="
							    << measuredPos2 << " => Perm Offset=" << newOffset
							    << " (readback=" << newReadback << ", satBin=" << satBin2
							    << ")." << __E__;
							dtc->SoftReset();
							usleep(100000);

							rtfPhaseEdgeRetried_ = true;
							{
								std::ostringstream rd;
								rd << "toggled RTF punched clock edge to "
								   << (newEdge ? "posedge" : "negedge")
								   << ", CFO Marker Pos=" << measuredPos2
								   << ", new Perm Offset=" << newOffset
								   << " (satBin=" << satBin2 << ")";
								rtfPhaseEdgeRetryDetail_ = rd.str();
							}
							__FE_COUT_INFO__
							    << "Edge-flip retry: " << rtfPhaseEdgeRetryDetail_
							    << "; retrying verify." << __E__;
							indicateSubIterationWork();
						}
						else if(rtfPhase || rtfMarker || otherFlags ||
						        hasRTFCounterErrors)
						{
							__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
							          << (hasRealROCs ? "3d" : "3c") << " ["
							          << real_roc_flow_reason_ << "]"
							          << " RTF offset verify FAILED"
							          << " (verified with " << markers
							          << " clock markers, " << ewmCount
							          << " event markers, " << hbCount
							          << " heartbeat packets)"
							          << (rtfPhaseEdgeRetried_
							                  ? " (after edge-flip retry: " +
							                        rtfPhaseEdgeRetryDetail_ + ")"
							                  : "")
							          << " (Phase " << (hasRealROCs ? "3b" : "3a")
							          << " edge fix passed):\n"
							          << getCFORTFSettingsStatusAndErrors();
							__FE_SS_THROW__;
						}
						else
						{
							uint32_t cdrUnlock =
							    dtc->ReadRXCDRUnlockCount(DTCLib::DTC_Link_CFO);
							uint32_t jaUnlock = dtc->ReadJitterAttenuatorUnlockCount();
							uint32_t jaRecLOS =
							    dtc->ReadJitterAttenuatorRecoveredClockLOSCount();
							uint32_t jaExtLOS =
							    dtc->ReadJitterAttenuatorExternalClockLOSCount();

							if(cdrUnlock || jaUnlock || jaRecLOS || jaExtLOS)
							{
								__FE_SS__ << "DTC " << getInterfaceUID() << " Phase "
								          << (hasRealROCs ? "3d" : "3c") << " ["
								          << real_roc_flow_reason_ << "]"
								          << " RTF offset verify PASSED"
								          << " but JA input clock instability detected."
								          << " CDR=" << cdrUnlock << " JA=" << jaUnlock
								          << " JA-Rec=" << jaRecLOS
								          << " JA-Ext=" << jaExtLOS << " (Phase "
								          << (hasRealROCs ? "3b" : "3a")
								          << " edge fix passed)";
								__FE_SS_THROW__;
							}

							__FE_COUT_INFO__
							    << "RTF offset verify passed — all CFO interface "
							       "errors and counters are 0."
							    << __E__;
						}
					}
				}
			}
		}
		if(!VStateMachine::getSubIterationWork())
		{
			timing_chain_first_substep_ = -1;
			indicateIterationWork();
		}
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_SYNC_E)
	{
		__FE_COUT__ << "Idle while CFO stops events..." << __E__;
		indicateIterationWork();
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ESTABLISH_ROC_CONFIG)
	{
		// Phase 4: every DTC sets up its ROC links (ROC links follow roc_mask_ only);
		//	the DCS setup and ROC configure steps that follow are for DTCs w/ real ROCs
		if(timing_chain_first_substep_ == -1)
			timing_chain_first_substep_ = getSubIterationIndex();

		int subStep = getSubIterationIndex() - timing_chain_first_substep_;
		__FE_COUT_INFO__ << "Phase 4 ROC and DCS Setup, sub-step=" << subStep << __E__;

		auto dtc = getDTC();

		if(subStep == 0)
		{
			// Step 1: SetupROCs per link. A DTC without real ROCs does not own its ROC
			// links (another FE instance with the real ROCs may). If any ROC link is
			// already on, that instance has set them up and nothing is touched. Only if
			// every ROC link is off does this DTC set them up from its own ROC config
			// (emulated or not, per EmulateInDTCHardware), so the timing chain reaches
			// the ROCs.
			bool setupLinks = hasRealROCs;
			if(!hasRealROCs)
			{
				bool anyLinkOn = false;
				for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
				{
					auto linkEnable = dtc->ReadLinkEnabled(DTCLib::DTC_ROC_Links[i]);
					if(linkEnable.TransmitEnable || linkEnable.ReceiveEnable)
					{
						anyLinkOn = true;
						break;
					}
				}
				setupLinks = !anyLinkOn;
				__FE_COUT__ << "No real ROCs: "
				            << (anyLinkOn ? "some ROC links are on, leaving all ROC "
				                            "links as they are"
				                          : "all ROC links are off, setting them up "
				                            "per config")
				            << " (roc_mask_=0x" << std::hex << roc_mask_
				            << " emulated_mask_=0x" << roc_emulated_mask_ << std::dec
				            << ")." << __E__;
			}
			else
				__FE_COUT__ << "Setting up ROC links with roc_mask_=0x" << std::hex
				            << roc_mask_ << " emulated_mask_=0x" << roc_emulated_mask_
				            << std::dec << __E__;

			for(size_t i = 0; setupLinks && i < DTCLib::DTC_ROC_Links.size(); ++i)
			{
				bool enabled  = ((roc_mask_ >> i) & 1);
				bool emulated = ((roc_emulated_mask_ >> i) & 1);

				if(!enabled)
					SetupROCs(DTCLib::DTC_Link_ID(i),
					          0,
					          1,
					          0,
					          DTCLib::DTC_ROC_Emulation_Type(0),
					          0);
				else if(!emulated)
				{
					bool clockMakersEnabled = false;
					if(getCFOandDTCRegisters()->isCRVDTCDesignFlavour())
						clockMakersEnabled = false;
					SetupROCs(DTCLib::DTC_Link_ID(i),
					          1,
					          clockMakersEnabled,
					          0,
					          DTCLib::DTC_ROC_Emulation_Type(0),
					          0);
				}
				else
					SetupROCs(DTCLib::DTC_Link_ID(i),
					          1,
					          1,
					          1,
					          DTCLib::DTC_ROC_Emulation_Type(0),
					          16);
			}

			if(!hasRealROCs)
				__FE_COUT__ << "ROC links are setup; no real ROCs, so skipping DCS "
				               "setup and ROC configure."
				            << __E__;
			else
			{
				// Step 2: Enable DCS Reception
				dtc->EnableDCSReception();

				// Step 3: CRV Punched Clock
				if(getCFOandDTCRegisters()->isCRVDTCDesignFlavour())
				{
					__FE_COUT__ << "Enable punched clock on CRV DTC." << __E__;
					dtc->SetPunchEnable();
				}

				// Step 4: SoftReset to clear lock counters
				dtc->SoftReset();

				// Check if ROC configure is needed
				bool doConfigureROCs = false;
				try
				{
					doConfigureROCs = Configurable::getSelfNode()
					                      .getNode("EnableROCConfigureStep")
					                      .getValue<bool>();
				}
				catch(...)
				{
				}

				if(doConfigureROCs)
					indicateSubIterationWork();
			}
		}
		else
		{
			// Step 5: ROC DCS-based configure (sub-iterations)
			// DTC acts as FESupervisor for its ROCs
			bool                     anyROCNeedsWork = false;
			std::vector<std::string> rocConfigureFailures;

			for(auto& roc : rocs_)
			{
				roc.second->VStateMachine::setIterationIndex(0);
				roc.second->VStateMachine::setSubIterationIndex(subStep - 1);
				roc.second->VStateMachine::clearIterationWork();
				roc.second->VStateMachine::clearSubIterationWork();

				const std::string rocLabel = "ROC " + roc.first + " on link " +
				                             std::to_string(roc.second->getLinkID());
				try
				{
					if(subStep == 1)
					{
						bool linkEmulated =
						    ((roc_emulated_mask_ >> roc.second->getLinkID()) & 1);
						if(!linkEmulated &&
						   !dtc->WaitForLinkReady(roc.second->getLinkID(), 1000, 2.0))
						{
							__FE_SS__ << rocLabel << " was not ready after 2s.";
							__FE_SS_THROW__;
						}
						if(!linkEmulated)  //no real ROC firmware behind an emulated link
						{
							roc.second->checkExpectedFirmwareVersion();
							recordROCFirmwareVersion(roc.first, *roc.second);
						}
						else
							rocFirmwareVersions_[roc.first] = "emulated link";
					}

					roc.second->configure();
				}
				catch(const std::runtime_error& rocConfigureError)
				{
					__FE_COUT_ERR__ << rocLabel << " failed to configure at sub-step "
					                << subStep << ": " << rocConfigureError.what()
					                << __E__;
					rocConfigureFailures.push_back(rocLabel + ": " +
					                               rocConfigureError.what());
					continue;
				}
				catch(...)
				{
					__FE_COUT_ERR__ << rocLabel << " failed to configure at sub-step "
					                << subStep << " with unknown exception." << __E__;
					rocConfigureFailures.push_back(rocLabel + ": unknown exception");
					continue;
				}

				if(roc.second->VStateMachine::getSubIterationWork())
				{
					anyROCNeedsWork = true;
					__FE_COUT__ << "ROC " << roc.first << " needs another sub-iteration."
					            << __E__;
				}
			}

			if(!rocConfigureFailures.empty())
			{
				__FE_SS__ << "DTC " << getInterfaceUID() << " Phase 4 ["
				          << real_roc_flow_reason_ << "] sub-step " << subStep << ": "
				          << rocConfigureFailures.size() << " of " << rocs_.size()
				          << " ROCs failed to configure:";
				for(const auto& rocConfigureFailure : rocConfigureFailures)
					ss << "\n  - " << rocConfigureFailure;
				__FE_SS_THROW__;
			}

			if(anyROCNeedsWork)
				indicateSubIterationWork();
		}
		if(!VStateMachine::getSubIterationWork())
		{
			timing_chain_first_substep_ = -1;
			indicateIterationWork();
		}
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_ROC_DATA_PATH)
	{
		// Phase 5: ROC Data Path Setup — only DTCs with real ROCs act
		if(!hasRealROCs)
		{
			if(roc_mask_)
			{
				bool enableSoftwareDRP = false;
				try
				{
					enableSoftwareDRP = getSelfNode()
					                        .getNode("EnableSoftwareDataRequestMode")
					                        .getValue<bool>();
				}
				catch(...)
				{
				}
				if(enableSoftwareDRP)
				{
					__FE_COUT__ << "Enabling Software Data Request Mode (no-ROC path)."
					            << __E__;
					getDTC()->EnableSoftwareDRP();
				}
				else
				{
					__FE_COUT__
					    << "Enabling Auto-generation of Data Requests (no-ROC path)."
					    << __E__;
					getDTC()->DisableSoftwareDRP();
				}
			}
			else
				__FE_COUT__ << "Idle — no ROC data path to set up." << __E__;
		}
		else
		{
			__FE_COUT_INFO__ << "Phase 5 ROC Data Path Setup." << __E__;

			auto dtc = getDTC();

			// Step 1: EVB register setup
			// EventBuilderMode doubles as the hardware event building enable:
			//	0 = EVB link (link 7) stays off, nonzero = EVB link enabled in Step 3.
			//	(Firmware never reads 0x9154 bits [23:16], so the value is free to use.)
			bool hardwareEventBuildingEnabled = false;
			dtc->DisableLink(DTCLib::DTC_Link_EVB);
			try
			{
				uint32_t dtcID =
				    getSelfNode().getNode("EventBuilderDTCID").getValue<uint32_t>();
				uint32_t mode =
				    getSelfNode().getNode("EventBuilderMode").getValue<uint32_t>();
				uint32_t partID =
				    getSelfNode().getNode("EventBuilderPartitionID").getValue<uint32_t>();
				uint32_t macIdx =
				    getSelfNode().getNode("EventBuilderMACIndex").getValue<uint32_t>();
				__FE_COUTV__(dtcID);
				__FE_COUTV__(mode);
				__FE_COUTV__(partID);
				__FE_COUTV__(macIdx);
				dtc->SetEVBInfo(dtcID, mode, partID, macIdx);
				hardwareEventBuildingEnabled = (mode != 0);
			}
			catch(...)
			{
				__FE_COUT_INFO__
				    << "Ignoring missing event building configuration values." << __E__;
			}

			// Step 2: Software DRP mode
			bool enableSoftwareDRP = false;
			try
			{
				enableSoftwareDRP = getSelfNode()
				                        .getNode("EnableSoftwareDataRequestMode")
				                        .getValue<bool>();
			}
			catch(...)
			{
			}
			if(enableSoftwareDRP)
			{
				__FE_COUT__ << "Enabling Software Data Request Mode..." << __E__;
				dtc->EnableSoftwareDRP();
			}
			else
			{
				__FE_COUT__ << "Enabling Auto-generation of Data Requests..." << __E__;
				dtc->DisableSoftwareDRP();
			}

			// Step 3: Enable EVB link only when hardware event building is configured
			if(hardwareEventBuildingEnabled)
			{
				__FE_COUT__ << "EventBuilderMode != 0: enabling EVB link (link 7)."
				            << __E__;
				dtc->EnableLink(DTCLib::DTC_Link_EVB);
			}
			else
				__FE_COUT__
				    << "EventBuilderMode == 0: leaving EVB link (link 7) disabled."
				    << __E__;

			// Step 4: Event Mode Required Mask
			uint32_t eventModeRequiredMask = 0;
			try
			{
				eventModeRequiredMask =
				    getSelfNode().getNode("EventModeRequiredMask").getValue<uint32_t>();
			}
			catch(...)
			{
				__FE_COUT_INFO__
				    << "No 'EventModeRequiredMask' field found. Default to 0x" << std::hex
				    << eventModeRequiredMask << __E__;
			}
			dtc->SetCFOEventModeRequiredMask(eventModeRequiredMask);

			__FE_COUT__ << "ROC Data Path Setup done." << __E__;
		}
		indicateIterationWork();
	}
	else if(step == CFOandDTCCoreVInterface::CONFIG_PHASE_FINAL_SOFT_RESET)
	{
		getDTC()->EnableLink(DTCLib::DTC_Link_CFO);
		__FE_COUT__
		    << "CFO link enabled; clearing detector emulator, releasing DAQ DMA "
		       "buffers, then Final SoftReset to clear errors before enabling CFO "
		       "operation."
		    << __E__;
		getDTC()->ClearDetectorEmulatorInUse();
		getDTC()->ReleaseAllBuffers(DTC_DMA_Engine_DAQ);
		getDTC()->SoftReset();

		// Last DTC phase. With a CFO in this subsystem, idle one more iteration so the
		// DTC finishes together with the CFO's phase 13 (today's behavior).
		// Do not reset the phase base here: other FEs in this subsystem may still be
		// iterating, so configure() will be called again and must keep returning a
		// phase past the last one. The base is reset only on first-iteration configure() entry.
		if(configSubsystemIterationTurn_ ==
		   CFOandDTCCoreVInterface::CONFIG_SUBSYSTEM_ITERATION_CFO_SUBSYSTEM)
			indicateIterationWork();
	}
	else
		__FE_COUT__ << "Do nothing while other configurable entities finish..." << __E__;

}  // end configureEventBuildingMode()

//==============================================================================
void DTCFrontEndInterface::configureLoopbackMode(int step)
{
	__FE_COUT_INFO__ << "configureLoopbackMode() " << step << __E__;

	if(emulate_cfo_)  //when no CFO, what is loopback mode?
	{
		__FE_SS__ << "There is no CFO! Loopback Mode is invalid." << __E__;
		__SS_THROW__;
	}

}  // end configureLoopbackMode()

//==============================================================================
// Phase 1 (Establish Clocks) for DTC.
//	Sub-step 0: ClearControlRegister (preserve edge bits), EVB link off, ROC links off, passthrough
//	Sub-step 1: JA setup — check lock, full reset if unlocked, mux-only if locked
//	Sub-steps 2+: JA lock polling (up to ~10 polls, 1s each)
void DTCFrontEndInterface::configureForTimingChain(int step)
{
	if(step == -1)
		step = getSubIterationIndex() - timing_chain_first_substep_;

	__FE_COUT_INFO__ << "configureForTimingChain() sub-step=" << step << __E__;

	switch(step)
	{
	case 0: {
		const uint32_t controlRegisterKeepMask = (1u << 5) | (1u << 6) | (1u << 7);
		getDTC()->ClearControlRegister(controlRegisterKeepMask);

		// EVB link (link 7) starts off for every DTC; Phase 5 re-enables it only
		// when EventBuilderMode != 0 on the real-ROC path.
		getDTC()->DisableLink(DTCLib::DTC_Link_EVB);

		// A DTC without real ROCs does not own its ROC links and leaves them alone;
		// a DTC with real ROCs takes them down while the control register and
		// jitter attenuator are reworked (see Phase 4).
		if(!has_real_roc_flow_)
			__FE_COUT__ << "No real ROCs: leaving ROC links untouched (roc_mask_=0x"
			            << std::hex << roc_mask_ << std::dec << ")." << __E__;
		else if(roc_mask_)
		{
			__FE_COUT__ << "Disabling configured ROC links (roc_mask_=0x" << std::hex
			            << roc_mask_ << std::dec << "), leaving CFO link untouched."
			            << __E__;
			for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
			{
				if((roc_mask_ >> i) & 1)
					getDTC()->DisableLink(DTCLib::DTC_ROC_Links[i]);
			}
		}

		getDTC()->DisableCFOLoopback();

		indicateSubIterationWork();
		break;
	}

	case 1: {
		__FE_COUTV__(configure_clock_);
		if(configure_clock_)
		{
			uint32_t select = 0;
			try
			{
				select = getSelfNode()
				             .getNode("JitterAttenuatorInputSource")
				             .getValue<uint32_t>();
			}
			catch(...)
			{
				__FE_COUT__ << "Defaulting Jitter Attenuator Input Source to select = "
				            << select << __E__;
			}
			__FE_COUTV__(select);
			//For DTC - 0 ==> CFO Control Link
			//For DTC - 1 ==> RTF copper clock
			//For DTC - 2 ==> FPGA FMC

			bool jaLocked = getCFOandDTCRegisters()->ReadJitterAttenuatorLocked();
			__FE_COUT__ << "JA locked before setup: " << jaLocked << __E__;

			bool alsoResetJA = !jaLocked;
			__FE_COUT__ << "Setting JA select=" << select
			            << " alsoResetJA=" << alsoResetJA << __E__;
			getCFOandDTCRegisters()->SetJitterAttenuatorSelect(select, alsoResetJA);
			__FE_COUT__ << "JA CSR: "
			            << getCFOandDTCRegisters()->FormatJitterAttenuatorCSR() << __E__;

			indicateSubIterationWork();
		}
		else
			__FE_COUT_INFO__ << "Skipping configure clock." << __E__;
		break;
	}

	default: {
		if(!configure_clock_)
		{
			__FE_COUT__ << "Clock configuration not enabled, nothing to poll." << __E__;
			break;
		}

		const int pollIndex = step - 2;
		const int maxPolls  = 10;

		if(getCFOandDTCRegisters()->ReadJitterAttenuatorLocked())
		{
			__FE_COUT_INFO__ << "JA locked after " << pollIndex << " poll(s)." << __E__;
			__FE_COUT__ << "JA CSR: "
			            << getCFOandDTCRegisters()->FormatJitterAttenuatorCSR() << __E__;
			break;
		}

		if(pollIndex < maxPolls)
		{
			sleep(1);
			__FE_COUT__ << "JA not locked, poll " << (pollIndex + 1) << "/" << maxPolls
			            << __E__;
			indicateSubIterationWork();
		}
		else
		{
			__FE_COUT_WARN__ << "JA failed to lock after " << maxPolls
			                 << " polls! Continuing anyway." << __E__;
			__FE_COUT__ << "JA CSR: "
			            << getCFOandDTCRegisters()->FormatJitterAttenuatorCSR() << __E__;
		}
		break;
	}
	}  // end switch

}  // end configureForTimingChain()

//==============================================================================
void DTCFrontEndInterface::halt(void)
{
	const std::string transitionStr = "Halting";

	resetConfigPhase();
	configSubsystemIterationTurn_ = (unsigned int)-1;
	timing_chain_first_substep_   = -1;

	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;
	__FE_COUTV__(transitionStr);

	if(bufferTestThreadStruct_)
	{
		__FE_COUT__ << "Attempting to halt Buffer Test thread... " << __E__;

		// start mutex scope
		{
			std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
			bufferTestThreadStruct_->exitThread_ = true;
		}
	}

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__ << transitionStr << " for hardware development mode!" << __E__;

		getDTC()->DisableCFOEmulation();  //stop Event Window Marker generation
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
	{
		__FE_COUT_INFO__ << transitionStr << " for Event Building mode!" << __E__;
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		__FE_COUT_INFO__ << transitionStr << " for Loopback mode!" << __E__;
		getDTC()->DisableCFOLoopback();
	}
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	for(auto& roc : rocs_)  // halt "as usual"
	{
		roc.second->halt();
	}

	__FE_COUT__ << "Halted." << __E__;

	// if(device_name_ == "DTC8")
	// {
	//	__FE_COUT__ << "Forcing abort" << __E__;
	//	abort();
	// }

	//	__FE_COUT__ << "HALT: DTC status" << __E__;
	//	readStatus();

	// if(runDataFile_.is_open())
	//	runDataFile_.close();
}  // end halt()

//==============================================================================
void DTCFrontEndInterface::pause(void)
{
	const std::string transitionStr = "Pausing";

	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;
	__FE_COUTV__(transitionStr);

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__ << transitionStr << " for hardware development mode!" << __E__;

		getDTC()->DisableCFOEmulation();  //stop Event Window Marker generation
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
	{
		__FE_COUT_INFO__ << transitionStr << " for Event Building mode!" << __E__;
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		__FE_COUT_INFO__ << transitionStr << " for Loopback mode!" << __E__;
		getDTC()->DisableCFOLoopback();
	}
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	for(auto& roc : rocs_)  // pause "as usual"
	{
		roc.second->pause();
	}

	//	__FE_COUT__ << "PAUSE: DTC status" << __E__;
	//	readStatus();

	__FE_COUT__ << "Paused." << __E__;
}  //end pause()

//==============================================================================
void DTCFrontEndInterface::stop(void)
{
	testAndUpdateTimeAlive("Stop");
	testRTFClockInEventBuildingMode("Stop");

	const std::string transitionStr = "Stopping";

	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;
	__FE_COUTV__(transitionStr);

	// Stop steps are ordered across subsystems (CFO stops event generation -> DTCs stop
	// -> artdaq stops): subsystem-iterations under a top-level, plain iterations when
	// standalone. Event generation stops at the system ready-for-stop step; the DTC stops
	// STOP_SUBSYSTEM_ITERATION_OFFSET_DTC steps after that. In hardware development mode
	// this DTC is the event generator (CFO emulation), so it stops at the system step itself.
	{
		const unsigned int systemMaxReady =
		    getSystemMaxReadyForEventGenerationStopIteration();
		const unsigned int dtcStopIteration =
		    systemMaxReady +
		    (operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV
		         ? 0
		         : CFOandDTCCoreVInterface::STOP_SUBSYSTEM_ITERATION_OFFSET_DTC);
		const unsigned int stopIteration = getSubsystemSyncStepIndex();
		if(stopIteration < dtcStopIteration)
		{
			__FE_COUT_INFO__ << "Delaying DTC stop until stop step " << dtcStopIteration
			                 << " (now " << stopIteration
			                 << ", event generation stops at step " << systemMaxReady
			                 << ")" << __E__;
			indicateSubsystemSyncStepWork();
			return;
		}
		__FE_COUT_INFO__ << "Stopping DTC at stop step " << stopIteration << __E__;
	}

	// Make sure Slow Controls polling is on after the run. start() pauses it for
	// the start sequence and running() resumes it a few seconds into the run; this
	// covers a stop that comes before that.
	resumeSlowControlsWhenRunning_ = false;
	{
		bool slowControlsEnable = true;
		try
		{
			slowControlsEnable =
			    getSelfNode().getNode("SlowControlsEnable").getValue<bool>();
		}
		catch(...)
		{
		}
		if(slowControlsEnable)
		{
			slowControlsWorkLoopShouldRun_ = true;
			__FE_COUT__ << "Resuming Slow Controls workloop at Stop." << __E__;
		}
	}

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__ << transitionStr << " for hardware development mode!" << __E__;

		getDTC()->DisableCFOEmulation();  //stop Event Window Marker generation
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
	{
		__FE_COUT_INFO__ << transitionStr << " for Event Building mode!" << __E__;
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		__FE_COUT_INFO__ << transitionStr << " for Loopback mode!" << __E__;
		getDTC()->DisableCFOLoopback();
	}
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	if(emulatorMode_)
	{
		__FE_COUT__ << "Emulator DTC stopping... # of ROCs = " << rocs_.size() << __E__;
		for(auto& roc : rocs_)
			roc.second->stop();
	}
	else  //not emulating all ROCs
	{
		__FE_COUT__ << "DTC stopping... # of ROCs = " << rocs_.size() << __E__;
		for(auto& roc : rocs_)
			roc.second->stop();
	}

	return;

	// must close data file on each possible return with call 'if(runDataFile_.is_open())
	// runDataFile_.close();'

	// if(emulatorMode_)
	// {
	//	__FE_COUT__ << "Emulator DTC stopping... # of ROCs = " << rocs_.size() << __E__;
	//	for(auto& roc : rocs_)
	//		roc.second->stop();

	//	// if(runDataFile_.is_open())
	//	//	runDataFile_.close();
	//	return;
	// }

	// int numberOfCAPTANPulses =
	//     getConfigurationManager()
	//	   ->getNode("/Mu2eGlobalsTable/SyncDemoConfig/NumberOfCAPTANPulses")
	//	   .getValue<unsigned int>();

	// __FE_COUTV__(numberOfCAPTANPulses);

	// // int stopIndex = getIterationIndex();

	// if(numberOfCAPTANPulses == 0)
	// {
	//	for(auto& roc : rocs_)	// stop "as usual"
	//	{
	//		roc.second->stop();
	//	}
	//	// if(runDataFile_.is_open())
	//	//	runDataFile_.close();
	//	// return;
	// }

	// if(stopIndex == 0)
	// {
	//	//		int i = 0;
	//	for(auto& roc : rocs_)
	//	{
	//		// re-align link
	//		roc.second->writeRegister(22, 0);
	//		roc.second->writeRegister(22, 1);

	//		// std::stringstream filename;
	//		// filename << "/home/mu2edaq/sync_demo/ots/" << device_name_ << "_ROC"
	//		//	    << roc.second->getLinkID() << "data.txt";
	//		// std::string filenamestring = filename.str();
	//		// datafile_[i].open(filenamestring);
	//		//	i++;
	//	}
	// }

	// if(stopIndex > numberOfCAPTANPulses)
	// {
	//	int i = 0;
	//	for(auto& roc : rocs_)
	//	{
	//		__FE_COUT_INFO__ << ".... ROC" << roc.second->getLinkID() << "-DTC link lost "
	//					  << roc.second->readDTCLinkLossCounter()
	//					  << " times" << __E__;
	//		datafile_[i].close();
	//		i++;
	//	}
	//	if(runDataFile_.is_open())
	//		runDataFile_.close();
	//	return;
	// }

	// int i = 0;
	// __FE_COUT__ << "Entering read timestamp loop..." << __E__;
	// for(auto& roc : rocs_)
	// {
	//	int timestamp_data = roc.second->readInjectedPulseTimestamp();

	//	__FE_COUT__ << "Read " << stopIndex << " -> " << device_name_ << " timestamp "
	//		    << timestamp_data << __E__;

	//	datafile_[i] << stopIndex << " " << timestamp_data << std::endl;
	//	i++;
	// }

	// indicateIterationWork();
	// return;
}  // end stop()

//==============================================================================
void DTCFrontEndInterface::resume(void)
{
	const std::string transitionStr = "Resuming";

	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;
	__FE_COUTV__(transitionStr);

	__FE_COUTV__(operatingMode_);
	__FE_COUTV__(emulatorMode_);

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__ << transitionStr << " for hardware development mode!" << __E__;

		uint32_t numberOfEventWindowMarkers =
		    getConfigurationManager()
		        ->getNode("/Mu2eGlobalsTable/SyncDemoConfig/NumberOfCAPTANPulses")
		        .getValue<unsigned int>();
		__FE_COUT__
		    << "Using 'numberOfCAPTANPulses' for number of Event Windows to generate: "
		    << numberOfEventWindowMarkers << __E__;

		SetCFOEmulatorFixedWidthEmulation(
		    1,                           //bool enable,
		    false,                       //bool useDetachedBufferTest,
		    "0x44 clocks",               //std::string eventDuration,
		    numberOfEventWindowMarkers,  //uint32_t numberOfEventWindowMarkers,
		    0,                           //uint64_t initialEventWindowTag,
		    1,                           //uint64_t eventWindowMode,
		    0,                           //bool enableClockMarkers,
		    !enable_software_drp_,       //bool enableAutogenDRP,
		    0,                           //bool saveBinaryDataToFile,
		    "Default",                   //filename
		    0,                           //bool saveSubeventHeadersToDataFile,
		    0,                           //bool doNotResetCounters
		    0,                           //bool skipBy32
		    0                            //unint32_t packetThresholdToSave )
		);
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
	{
		__FE_COUT_INFO__ << transitionStr << " for Event Building mode!" << __E__;
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		__FE_COUT_INFO__ << transitionStr << " for Loopback mode!" << __E__;
		loopbackTest();
	}
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	for(auto& roc : rocs_)  // resume "as usual"
	{
		roc.second->resume();
	}

	//	__FE_COUT__ << "RESUME: DTC status" << __E__;
	//	readStatus();

	__FE_COUT__ << "Resumed." << __E__;
}  // end resume()

//==============================================================================
void DTCFrontEndInterface::start(std::string runNumber)
{
	testAndUpdateTimeAlive("Start");
	testRTFClockInEventBuildingMode("Start");

	const std::string transitionStr = "Starting";

	__FE_COUTV__(skipInit_);
	if(skipInit_)
		return;
	__FE_COUTV__(transitionStr);

	// Pause Slow Controls polling for the duration of the run, so its DCS
	// traffic on the DTC cannot contend with the DAQ while running. Resumed
	// in stop(). Idempotent: start() may be called more than once per run
	// across subsystem-iteration steps.
	{
		bool slowControlsEnable = true;
		try
		{
			slowControlsEnable =
			    getSelfNode().getNode("SlowControlsEnable").getValue<bool>();
		}
		catch(...)
		{
		}
		if(slowControlsEnable)
		{
			// exchange() tells whether the loop was still allowed to run: only then
			// can a channel read be in flight, and it must finish before the ROCs
			// are touched (the loop stops at the next channel once the flag is false)
			const bool wasRunning = slowControlsWorkLoopShouldRun_.exchange(false);
			__FE_COUT__ << "Pausing Slow Controls workloop for Start." << __E__;
			if(wasRunning)
				sleep(1);
		}
		// resumed by running() once the last start step is done (see the end of
		// this function); it stays paused if the start fails or returns early
		resumeSlowControlsWhenRunning_ = false;
	}

	runningCallCount_ = 0;
	rocRunningStatus_.clear();
	for(auto& roc : rocs_)
		rocRunningStatus_[roc.second->getLinkID()] = true;

	__FE_COUTV__(operatingMode_);
	__FE_COUTV__(emulatorMode_);

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		__FE_COUT_INFO__ << transitionStr << " for hardware development mode!" << __E__;

		uint32_t numberOfEventWindowMarkers =
		    getConfigurationManager()
		        ->getNode("/Mu2eGlobalsTable/SyncDemoConfig/NumberOfCAPTANPulses")
		        .getValue<unsigned int>();
		__FE_COUT__
		    << "Using 'numberOfCAPTANPulses' for number of Event Windows to generate: "
		    << numberOfEventWindowMarkers << __E__;

		if(numberOfEventWindowMarkers != uint32_t(0))
		{
			__FE_COUT__ << "Using 'numberOfCAPTANPulses' for number of Event Windows to "
			               "generate: "
			            << numberOfEventWindowMarkers << __E__;

			SetCFOEmulatorFixedWidthEmulation(
			    1,                           //bool enable,
			    false,                       //bool useDetachedBufferTest,
			    "0x44 clocks",               //std::string eventDuration,
			    numberOfEventWindowMarkers,  //uint32_t numberOfEventWindowMarkers,
			    0,                           //uint64_t initialEventWindowTag,
			    1,                           //uint64_t eventWindowMode,
			    0,                           //bool enableClockMarkers,
			    !enable_software_drp_,       //bool enableAutogenDRP,
			    0,                           //bool saveBinaryDataToFile,
			    "Default",                   //filename
			    0,                           //bool saveSubeventHeadersToDataFile,
			    0,                           //bool doNotResetCounters
			    0,                           //bool skipBy32
			    0                            //unint32_t packetThresholdToSave)
			);
		}
		else
		{
			__FE_COUT__ << "'numberOfCAPTANPulses' set to 0, skipping "
			               "SetCFOEmulatorFixedWidthEmulation"
			            << __E__;
		}

		getDTC()->SoftReset();  //reset counters
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
	{
		__FE_COUT_INFO__ << transitionStr << " for Event Building mode!" << __E__;

		const unsigned int systemMinReady =
		    getSystemMinReadyForEventGenerationStartIteration();
		// Start steps are ordered across subsystems (DTC SoftReset -> artdaq -> DTC final
		// SoftReset -> CFO run plan): subsystem-iterations under a top-level, plain
		// iterations when standalone.
		const unsigned int startIteration = getSubsystemSyncStepIndex();

		if(startIteration == 0 && has_real_roc_flow_)
		{
			__FE_COUT__ << "Issuing DTC SoftReset before starting ROCs..." << __E__;
			getDTC()->SoftReset();
			for(auto& roc : rocs_)
			{
				__FE_COUT__ << "Starting ROC " << __E__;
				roc.second->start(runNumber);
				__FE_COUT__ << "Done starting ROC" << __E__;
			}
		}

		if(startIteration < systemMinReady - 1)
		{
			indicateSubsystemSyncStepWork();
			return;
		}

		if(startIteration == systemMinReady - 1 && getSubIterationIndex() == 0 &&
		   has_real_roc_flow_)
			getDTC()->SoftReset();
		usleep(500000);  // wait 100 ms for DTC to reset counters
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		__FE_COUT_INFO__ << transitionStr << " for Loopback mode!" << __E__;
		// loopbackTest();
		return;
	}
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	// The last start step is done: let running() switch the Slow Controls workloop
	// on again, a few seconds into the run. start() pauses it so that its reads do
	// not collide with the register access of the start sequence.
	{
		bool slowControlsEnable = true;
		try
		{
			slowControlsEnable =
			    getSelfNode().getNode("SlowControlsEnable").getValue<bool>();
		}
		catch(...)
		{
		}
		resumeSlowControlsWhenRunning_ = slowControlsEnable;
	}

	return;

	// /////////////////////////////
	// /////////////////////////////
	// ///////////////////////////// old start
	// ///////////////////////////// old start
	// ///////////////////////////// old start
	// ///////////////////////////// old start
	// /////////////////////////////
	// /////////////////////////////

	// // open a file for this run number to write data to, if it hasn't been opened yet
	// // define a data file
	// if(!artdaqMode_)
	// {
	//	std::string runDataFilename = std::string(__ENV__("OTSDAQ_DATA")) + "/RunData_" +
	//				      runNumber + "_" + device_name_ + ".dat";

	//	__FE_COUTV__(runDataFilename);
	//	if(runDataFile_.is_open())
	//	{
	//		__SS__
	//		    << "File was left open! How was this possible -  open data file RunData: "
	//		    << runDataFilename << __E__;
	//		__SS_THROW__;
	//	}

	//	runDataFile_.open(runDataFilename, std::ios::out | std::ios::app);

	//	if(runDataFile_.fail())
	//	{
	//		__SS__ << "FAILED to open data file RunData: " << runDataFilename << __E__;
	//		__SS_THROW__;
	//	}

	// }  // end local run file creation

	// if(emulatorMode_)
	// {
	//	__FE_COUT__ << "Emulator DTC starting... # of ROCs = " << rocs_.size() << __E__;
	//	for(auto& roc : rocs_)
	//	{
	//		__FE_COUT__ << "Starting ROC ";
	//		roc.second->start(runNumber);
	//		__FE_COUT__ << "Done starting ROC";
	//	}
	//	return;
	// }

	// int numberOfLoopbacks =
	//     getConfigurationManager()
	//	   ->getNode("/Mu2eGlobalsTable/SyncDemoConfig/NumberOfLoopbacks")
	//	   .getValue<unsigned int>();

	// __FE_COUTV__(numberOfLoopbacks);

	// // int stopIndex = getIterationIndex();

	// if(numberOfLoopbacks == 0)
	// {
	//	for(auto& roc : rocs_)	// start "as usual"
	//	{
	//		roc.second->start(runNumber);
	//	}
	//	return;
	// }

	// __FE_COUT_INFO__ << device_name_ << " Ignoring loopback for now..." << __E__;
	// return;  // for now ignore loopback mode

	// const int numberOfChains = 1;
	// // int	link[numberOfChains] = {0};

	// const int numberOfDTCsPerChain = 1;

	// const int numberOfROCsPerDTC = 1;  // assume these are ROC0 and ROC1

	// // To do loopbacks on all CFOs, first have to setup all DTCs, then the CFO
	// // (this method) work per iteration.	 Loop back done on all chains (in this
	// // method), assuming the following order: i	DTC0  DTC1  ...	 DTCN 0	 ROC0
	// // none  ...	 none 1	 ROC1  none  ...  none 2  none	ROC0  ...  none 3  none
	// // ROC1  ...	 none
	// // ...
	// // N-1  none	 none  ...  ROC0
	// // N	 none  none  ...  ROC1

	// int totalNumberOfMeasurements =
	//     numberOfChains * numberOfDTCsPerChain * numberOfROCsPerDTC;

	// int loopbackIndex = getIterationIndex();

	// if(loopbackIndex == 0)  // start
	// {
	//	initial_9100_ = registerRead(0x9100);
	//	initial_9114_ = registerRead(0x9114);
	//	indicateIterationWork();
	//	return;
	// }

	// if(loopbackIndex > totalNumberOfMeasurements)  // finish
	// {
	//	__FE_COUT_INFO__ << device_name_ << " loopback DONE" << __E__;

	//	if(checkLinkStatus() == 1)
	//	{
	//		//	__FE_COUT_INFO__ << device_name_ << " links OK 0x" << std::hex <<
	//		//	registerRead(0x9140) << std::dec << __E__;
	//	}
	//	else
	//	{
	//		//	__FE_COUT_INFO__ << device_name_ << " links not OK 0x" << std::hex <<
	//		//	registerRead(0x9140) << std::dec << __E__;
	//	}

	//	if(0)
	//		for(auto& roc : rocs_)
	//		{
	//			__FE_COUT_INFO__ << ".... ROC" << roc.second->getLinkID() << "-DTC link lost "
	//						  << roc.second->readDTCLinkLossCounter()
	//						  << " times";
	//		}

	//	registerWrite(0x9100, initial_9100_);
	//	registerWrite(0x9114, initial_9114_);

	//	return;
	// }

	// //=========== Perform loopback=============

	// // where are we in the procedure?
	// unsigned int activeROC = (loopbackIndex - 1) % numberOfROCsPerDTC;

	// int activeDTC = -1;

	// for(int nDTC = 0; nDTC < numberOfDTCsPerChain; nDTC++)
	// {
	//	if((loopbackIndex - 1) >= (nDTC * numberOfROCsPerDTC) &&
	//	   (loopbackIndex - 1) < ((nDTC + 1) * numberOfROCsPerDTC))
	//	{
	//		activeDTC = nDTC;
	//	}
	// }

	// // __FE_COUT__ << "loopback index = " << loopbackIndex
	// //	<< " activeDTC = " << activeDTC
	// //		<< " activeROC = " << activeROC
	// //		<< __E__;

	// if(activeDTC == dtc_location_in_chain_)
	// {
	//	__FE_COUT__ << "DTC" << activeDTC << "loopback mode ENABLE" << __E__;
	//	int dataInReg	= registerRead(0x9100);
	//	int dataToWrite = dataInReg & 0xefffffff;  // bit 28 = 0
	//	registerWrite(0x9100, dataToWrite);
	// }
	// else
	// {
	//	// this DTC is lower in chain than the one being looped.  Pass the loopback
	//	// signal through
	//	__FE_COUT__ << "active DTC = " << activeDTC
	//		    << " is NOT this DTC = " << dtc_location_in_chain_
	//		    << "... pass signal through" << __E__;

	//	int dataInReg	= registerRead(0x9100);
	//	int dataToWrite = dataInReg | 0x10000000;  // bit 28 = 1
	//	registerWrite(0x9100, dataToWrite);
	// }

	// int ROCToEnable =
	//     0x00004040 |
	//     (0x101 << activeROC);  // enables TX and Rx to CFO (bit 6) and appropriate ROC
	// __FE_COUT__ << "enable ROC " << activeROC << " --> 0x" << std::hex << ROCToEnable
	//	       << std::dec << __E__;

	// registerWrite(0x9114, ROCToEnable);

	// indicateIterationWork();  // FIXME -- go back to including the ROC (could not 'read'
	//			     // for some reason)
	// return;
	// // Re-align the links for the activeROC
	// for(auto& roc : rocs_)
	// {
	//	if(roc.second->getLinkID() == activeROC)
	//	{
	//		__FE_COUT__ << "... ROC realign link... " << __E__;
	//		roc.second->writeRegister(22, 0);
	//		roc.second->writeRegister(22, 1);
	//	}
	// }

	// indicateIterationWork();
	// return;
}  // end start()

//==============================================================================
// return true to keep running
unsigned int DTCFrontEndInterface::getMinReadyForEventGenerationStartIteration(void) const
{
	// DTC needs iteration 0 (SoftReset + start ROCs), iteration 1 (wait for
	// artdaq to finish starting), and iteration 2 (post-artdaq SoftReset).
	// So the system is not ready for event generation until iteration 3.
	unsigned int maxIteration = 3;
	for(const auto& rocPair : rocs_)
	{
		unsigned int val = rocPair.second->getMinReadyForEventGenerationStartIteration();
		if(val > maxIteration)
			maxIteration = val;
	}
	return maxIteration;
}  // end getMinReadyForEventGenerationStartIteration()

//==============================================================================
// The Stop step by which this DTC and its ROCs are ready for event generation to stop.
//	The DTC itself needs nothing before event generation stops (0); a ROC can ask for more.
unsigned int DTCFrontEndInterface::getMaxReadyForEventGenerationStopIteration(void) const
{
	unsigned int maxIteration = 0;
	for(const auto& rocPair : rocs_)
	{
		unsigned int rocIteration =
		    rocPair.second->getMaxReadyForEventGenerationStopIteration();
		if(rocIteration > maxIteration)
			maxIteration = rocIteration;
	}
	return maxIteration;
}  // end getMaxReadyForEventGenerationStopIteration()

//==============================================================================
bool DTCFrontEndInterface::running(void)
{
	if(skipInit_)
		return false;

	++runningCallCount_;

	// running() is called about once per second. Resume Slow Controls on the 5th
	// call after the last start step, i.e. a few seconds into the run.
	if(resumeSlowControlsWhenRunning_ && runningCallCount_ >= 5)
	{
		resumeSlowControlsWhenRunning_ = false;
		slowControlsWorkLoopShouldRun_ = true;
		__FE_COUT_INFO__ << "Resuming Slow Controls workloop while running." << __E__;
	}

	if(runningCallCount_ % 5 == 0)
	{
		testAndUpdateTimeAlive("Running");
		testRTFClockInEventBuildingMode("Running");
	}

	if(runningCallCount_ == 1)
	{
		__FE_COUTV__(operatingMode_);
		__FE_COUTV__(emulatorMode_);
	}

	if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_HARDWARE_DEV)
	{
		if(runningCallCount_ == 1)
			__FE_COUT_INFO__ << "Running for hardware development mode!" << __E__;
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING ||
	        operatingMode_ ==
	            CFOandDTCCoreVInterface::CONFIG_MODE_EVENT_BUILDING_AND_SYNC)
	{
		if(runningCallCount_ == 1)
			__FE_COUT_INFO__ << "Running for Event Building mode!" << __E__;
	}
	else if(operatingMode_ == CFOandDTCCoreVInterface::CONFIG_MODE_LOOPBACK)
	{
		if(runningCallCount_ == 1)
			__FE_COUT_INFO__ << "Running for Loopback mode!" << __E__;
	}
	else
	{
		__FE_SS__ << "Unknown system operating mode: " << operatingMode_ << __E__
		          << " Please specify a valid operating mode in the 'Mu2eGlobalsTable.'"
		          << __E__;
		__FE_SS_THROW__;
	}

	for(auto& roc : rocs_)
	{
		DTCLib::DTC_Link_ID linkID = roc.second->getLinkID();
		if(!rocRunningStatus_[linkID])
			continue;
		if(!roc.second->running())
		{
			rocRunningStatus_[linkID] = false;
			__FE_COUT__ << "ROC '" << roc.first << "' on link " << linkID
			            << " done running" << __E__;
		}
	}

	if(WorkLoop::continueWorkLoop_)
		sleep(1);
	return true;

	// /////////////////////////////
	// /////////////////////////////
	// ///////////////////////////// old running
	// ///////////////////////////// old running
	// ///////////////////////////// old running
	// ///////////////////////////// old running
	// /////////////////////////////
	// /////////////////////////////

	// //	if(artdaqMode_) {
	// //	  __FE_COUT__ << "Running in artdaqmode" << __E__;
	// return true;
	// //	}
	// if(emulatorMode_)
	// {
	//	__FE_COUT__ << "Emulator DTC running... # of ROCs = " << rocs_.size() << __E__;
	//	bool stillRunning = false;
	//	for(auto& roc : rocs_)
	//		stillRunning = stillRunning || roc.second->running();

	//	return stillRunning;
	// }

	// // first setup DTC and CFO.	This is stolen from "getheartbeatanddatarequest"

	// //	auto start = DTCLib::DTC_EventWindowTag(static_cast<uint64_t>(timestampStart));

	// //	 std::time_t current_time;

	// bool incrementTimestamp = true;

	// uint32_t cfodelay = 10000;  // have no idea what this is, but 1000 didn't work (don't
	//			       // know if 10000 works, either)
	// int		requestsAhead  = 0;
	// unsigned int number	       = -1;  // largest number of events?
	// unsigned int timestampStart = 0;

	// auto device = getDTC()->GetDevice();
	// // auto initTime = device->GetDeviceTime();
	// device->ResetDeviceTime();
	// // auto afterInit = std::chrono::steady_clock::now();

	// if(emulate_cfo_ == 1)
	// {
	//	registerWrite(
	//	    0x9100, 0x40008404);  // bit 30 = CFO emulation enable, bit 15 = CFO
	//				  // emulation mode, bit 2 = DCS enable
	//				  // bit 10 turns off retry which isn't working right now
	//	sleep(1);

	//	// set number of null heartbeats
	//	// registerWrite(0x91BC, 0x0);
	//	registerWrite(0x91BC, 0x10);  // new incantaton from Rick K. 12/18/2019
	//	//	  sleep(1);

	//	// # Send data
	//	// #disable 40mhz marker
	//	registerWrite(0x91f4, 0x0);
	//	//	  sleep(1);

	//	// #set num dtcs
	//	registerWrite(0x9158, 0x1);
	//	//	  sleep(1);

	//	bool	 useSWCFOEmulator = true;
	//	uint16_t debugPacketCount = 0;
	//	auto	 debugType	  = DTCLib::DTC_DebugType_SpecialSequence;
	//	bool	 stickyDebugType  = true;
	//	bool	 quiet		  = false;
	//	bool	 asyncRR	  = false;
	//	bool	 forceNoDebugMode = true;

	//	DTCLib::DTCSoftwareCFO* EmulatedCFO_ =
	//	    new DTCLib::DTCSoftwareCFO(getDTC(),
	//				       useSWCFOEmulator,
	//				       debugPacketCount,
	//				       debugType,
	//				       stickyDebugType,
	//				       quiet,
	//				       asyncRR,
	//				       forceNoDebugMode);

	//	EmulatedCFO_->SendRequestsForRange(
	//	    number,
	//	    DTCLib::DTC_EventWindowTag(static_cast<uint64_t>(timestampStart)),
	//	    incrementTimestamp,
	//	    cfodelay,
	//	    requestsAhead);

	//	// auto readoutRequestTime = device->GetDeviceTime();
	//	device->ResetDeviceTime();
	//	// auto afterRequests = std::chrono::steady_clock::now();
	// }

	// while(WorkLoop::continueWorkLoop_)
	// {
	//	registerWrite(
	//	    0x9100, 0x40008404);  // bit 30 = CFO emulation enable, bit 15 = CFO
	//				  // emulation mode, bit 2 = DCS enable
	//				  // bit 10 turns off retry which isn't working right now
	//	sleep(1);

	//	// set number of null heartbeats
	//	// registerWrite(0x91BC, 0x0);
	//	registerWrite(0x91BC, 0x10);  // new incantaton from Rick K. 12/18/2019
	//	//	  sleep(1);

	//	// # Send data
	//	// #disable 40mhz marker
	//	registerWrite(0x91f4, 0x0);
	//	//	  sleep(1);

	//	// #set num dtcs
	//	registerWrite(0x9158, 0x1);
	//	//	  sleep(1);

	//	bool	 useSWCFOEmulator = true;
	//	uint16_t debugPacketCount = 0;
	//	auto	 debugType	  = DTCLib::DTC_DebugType_SpecialSequence;
	//	bool	 stickyDebugType  = true;
	//	bool	 quiet		  = false;
	//	bool	 asyncRR	  = false;
	//	bool	 forceNoDebugMode = true;

	//	DTCLib::DTCSoftwareCFO* EmulatedCFO_ =
	//	    new DTCLib::DTCSoftwareCFO(getDTC(),
	//				       useSWCFOEmulator,
	//				       debugPacketCount,
	//				       debugType,
	//				       stickyDebugType,
	//				       quiet,
	//				       asyncRR,
	//				       forceNoDebugMode);

	//	EmulatedCFO_->SendRequestsForRange(
	//	    number,
	//	    DTCLib::DTC_EventWindowTag(static_cast<uint64_t>(timestampStart)),
	//	    incrementTimestamp,
	//	    cfodelay,
	//	    requestsAhead);

	//	// auto readoutRequestTime = device->GetDeviceTime();
	//	device->ResetDeviceTime();
	//	// auto afterRequests = std::chrono::steady_clock::now();
	// }

	// while(WorkLoop::continueWorkLoop_)
	// {
	//	for(auto& roc : rocs_)
	//	{
	//		roc.second->running();
	//	}

	//	// print out stuff
	//	unsigned quietCount = 20;
	//	bool	 quiet	    = false;

	//	std::stringstream ostr;
	//	ostr << std::endl;

	//	//		std::cout << "Buffer Read " << std::dec << ii << std::endl;
	//	mu2e_databuff_t* buffer;
	//	auto		 tmo_ms = 1500;
	//	__FE_COUT__ << "util - before read for DAQ in running";
	//	auto sts = device->read_data(
	//	    DTC_DMA_Engine_DAQ, reinterpret_cast<void**>(&buffer), tmo_ms);
	//	__FE_COUT__ << "util - after read for DAQ in running "
	//		    << " sts=" << sts << ", buffer=" << (void*)buffer;

	//	if(sts > 0)
	//	{
	//		void* readPtr = &buffer[0];
	//		auto  bufSize = static_cast<uint16_t>(*static_cast<uint64_t*>(readPtr));
	//		readPtr	      = static_cast<uint8_t*>(readPtr) + 8;

	//		__FE_COUT__ << "Buffer reports DMA size of " << std::dec << bufSize
	//			    << " bytes. Device driver reports read of " << sts << " bytes,"
	//			    << std::endl;

	//		__FE_COUT__ << "util - bufSize is " << bufSize;
	//		outputStream.write(static_cast<char*>(readPtr), sts - 8);
	//		auto maxLine = static_cast<unsigned>(ceil((sts - 8) / 16.0));
	//		__FE_COUT__ << "maxLine " << maxLine;
	//		for(unsigned line = 0; line < maxLine; ++line)
	//		{
	//			ostr << "0x" << std::hex << std::setw(5) << std::setfill('0') << line
	//			     << "0: ";
	//			for(unsigned byte = 0; byte < 8; ++byte)
	//			{
	//				if(line * 16 + 2 * byte < sts - 8u)
	//				{
	//					auto thisWord =
	//					    reinterpret_cast<uint16_t*>(buffer)[4 + line * 8 + byte];
	//					ostr << std::setw(4) << static_cast<int>(thisWord) << " ";
	//				}
	//			}

	//			ostr << std::endl;
	//			//	std::cout << ostr.str();

	//			//     __SET_ARG_OUT__("readData", ostr.str());	 // write to data file

	//			// don't write data to the log file, only the data file
	//			// __FE_COUT__ << ostr.str();

	//			if(maxLine > quietCount * 2 && quiet && line == (quietCount - 1))
	//			{
	//				line =
	//				    static_cast<unsigned>(ceil((sts - 8) / 16.0)) - (1 + quietCount);
	//			}
	//		}
	//	}
	//	device->read_release(DTC_DMA_Engine_DAQ, 1);

	//	ostr << std::endl;

	//	if(runDataFile_.is_open())
	//	{
	//		runDataFile_ << ostr.str();
	//		runDataFile_.flush();  // flush to disk
	//	}
	//	//__FE_COUT__ << ostr.str();

	//	delete EmulatedCFO_;

	//	break;
	// }
	// return true;
}  // end running()

//==============================================================================
namespace
{
/// First line of an exception message, for compact per-link summaries (the full
/// message is still written to the log).
std::string firstLineOf(const std::string& msg)
{
	std::string line = msg.substr(0, msg.find('\n'));
	while(line.size() &&
	      (line.back() == ' ' || line.back() == '\t' || line.back() == '\r'))
		line.pop_back();
	return line;
}
}  // namespace

//==============================================================================
// rocRead
//========================================================================
void DTCFrontEndInterface::ReadROC(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	DTCLib::roc_address_t address = __GET_ARG_IN__("address", DTCLib::roc_address_t);
	__FE_COUTV__((unsigned int)address);

	bool failOnException =
	    __GET_ARG_IN__("Fail on Exception (Default := true)", bool, true);
	__FE_COUTV__(failOnException);

	std::stringstream resultHeader;
	resultHeader << "Reading ROC Address " << address << "(0x" << std::hex
	             << (unsigned int)address << ") for ROC(s):\n";

	bool        found = false;
	std::string readResults;
	std::string failedRocResults;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;

			std::string rocLabel =
			    "(" + std::to_string(static_cast<uint8_t>(roc.second->getLinkID())) +
			    ") ";

			DTCLib::roc_data_t readData = 0;
			std::string        readError;
			try
			{
				if(emulatorMode_)
					readData = roc.second->readRegister(address);
				else
					readData =
					    getDTC()->ReadROCRegister(roc.second->getLinkID(), address, 300);
			}
			catch(const std::exception& e)
			{
				readError = e.what();
			}
			catch(...)
			{
				readError = "Unknown exception during ROC read.";
			}

			if(readError.size())
			{
				if(failOnException)  //give user feedback on ROC status if exception caught
				{
					__SS__
					    << "Error during ROC read of link " << roc.second->getLinkID()
					    << " - check that the ROC is enabled and ready; here is the DTC "
					       "ROC setup: "
					    << getDTC()->FormattedRegDump(
					           0, getDTC()->formattedROCEmulationFunctions_)
					    << "\nHere was the error: " << readError << __E__;
					__SS_THROW__;
				}

				__FE_COUT_WARN__
				    << "ROC read of link " << roc.second->getLinkID()
				    << " failed, continuing with remaining ROCs: " << readError << __E__;
				if(failedRocResults.size())
					failedRocResults += ", ";
				failedRocResults +=
				    std::to_string(static_cast<uint8_t>(roc.second->getLinkID()));
				continue;
			}

			char readDataStr[100];
			sprintf(readDataStr, "0x%x", readData);
			if(readResults.size())
				readResults += ", ";
			if(rocLinkIndex == DTC_Link_ALL || usingRocMask)
				readResults += rocLabel;
			readResults += readDataStr;

			__FE_COUT__ << "readData"
			            << ": 0x" << std::hex << readData << std::dec << __E__;
		}
	}  //end roc exec loop

	if(found)
	{
		std::string result =
		    resultHeader.str() +
		    (readResults.size() ? readResults : std::string("no ROC read successfully"));
		if(failedRocResults.size())
			result += "\nFailed ROC(s): " + failedRocResults;
		__SET_ARG_OUT__("readData", result);
		return;
	}

	__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
	          << " not found (-1 targets only ROCs present in the configuration)!"
	          << __E__;
	__FE_SS_THROW__;
}  // end ReadROC()

//==============================================================================
void DTCFrontEndInterface::ROCFirmwareInventory(__ARGS__)
{
	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
		usingRocMask = true;

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);

	std::stringstream result;
	result << "ROC Firmware Inventory\n";
	result << "======================\n";
	result << "\n";

	std::stringstream jsonArray;
	jsonArray << "[";
	bool jsonFirst = true;

	bool found       = false;
	bool wroteHeader = false;

	for(auto& roc : rocs_)
	{
		const auto linkID = roc.second->getLinkID();
		if((!usingRocMask && (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		                      linkID == rocLinkIndex)) ||
		   (usingRocMask && ((1 << (int(linkID) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			try
			{
				if(!wroteHeader)
				{
					const std::string header = roc.second->getFirmwareInventoryHeader();
					result << std::left << std::setw(6) << "Link" << std::setw(24)
					       << "ROC_UID" << header << "\n";
					result << std::string(6 + 24 + header.size(), '-') << "\n";
					wroteHeader = true;
				}
				result << std::left << std::setw(6)
				       << static_cast<unsigned int>(static_cast<uint8_t>(linkID))
				       << std::setw(24) << roc.first
				       << roc.second->getFirmwareInventoryRow() << "\n";

				// Build JSON entry
				std::string rocJson = roc.second->getFirmwareInventoryJSON();
				if(!jsonFirst)
					jsonArray << ",";
				jsonFirst = false;
				// Wrap ROC JSON with link and rocUID fields
				jsonArray << "{\"link\":"
				          << static_cast<unsigned int>(static_cast<uint8_t>(linkID))
				          << ",\"rocUID\":\"" << roc.first << "\""
				          << ",\"error\":false"
				          << ",\"data\":" << rocJson << "}";
			}
			catch(const std::exception& e)
			{
				if(!wroteHeader)
				{
					result << std::left << std::setw(6) << "Link" << std::setw(24)
					       << "ROC_UID"
					       << "Status\n";
					result << std::string(70, '-') << "\n";
					wroteHeader = true;
				}
				result << std::left << std::setw(6)
				       << static_cast<unsigned int>(static_cast<uint8_t>(linkID))
				       << std::setw(24) << roc.first << "ERROR: " << e.what() << "\n";

				// JSON entry for error case
				if(!jsonFirst)
					jsonArray << ",";
				jsonFirst = false;
				// Escape error message for JSON
				std::string errMsg = e.what();
				{
					std::string eo;
					eo.reserve(errMsg.size());
					for(size_t ei = 0; ei < errMsg.size(); ++ei)
					{
						char c = errMsg[ei];
						if(c == '"')
							eo += "\\\"";
						else if(c == '\\')
							eo += "\\\\";
						else if(c == '\n')
							eo += "\\n";
						else if(c == '\r')
							eo += "\\r";
						else if(c == '\t')
							eo += "\\t";
						else if(static_cast<unsigned char>(c) < 0x20)
							eo += ' ';
						else
							eo += c;
					}
					errMsg = eo;
				}
				jsonArray << "{\"link\":"
				          << static_cast<unsigned int>(static_cast<uint8_t>(linkID))
				          << ",\"rocUID\":\"" << roc.first << "\""
				          << ",\"error\":true"
				          << ",\"errorMessage\":\"" << errMsg << "\""
				          << ",\"data\":{}}";
			}
		}
	}

	jsonArray << "]";

	if(!found)
	{
		__FE_COUT_WARN__ << "No ROCs found for Target ROC or Mask 0x" << std::hex
		                 << rocLinkIndexVal << std::dec
		                 << ". Returning DTC self-info only." << __E__;
		result << "No ROCs found for this DTC.\n";
	}

	// Build DTC self-info JSON using public API
	std::stringstream dtcJson;
	try
	{
		auto*       dtc           = getDTC();
		std::string designVersion = dtc->ReadDesignVersionNumber();
		std::string designDate    = dtc->ReadDesignDate();
		std::string designType    = dtc->ReadDesignType();
		std::string linkSpeed     = dtc->ReadDesignLinkSpeed();
		std::string vivadoVersion = dtc->ReadVivadoVersionNumber();
		double      fpgaTemp      = dtc->ReadFPGATemperature();
		int         devIndex      = dtc->GetDevice()->getDeviceIndex();
		std::string driverVersion = dtc->GetDevice()->get_driver_version();

		// Escape strings for JSON safety (quotes, backslashes, control chars)
		auto jsonEscape = [](std::string& s) {
			std::string out;
			out.reserve(s.size());
			for(size_t i = 0; i < s.size(); ++i)
			{
				char c = s[i];
				switch(c)
				{
				case '"':
					out += "\\\"";
					break;
				case '\\':
					out += "\\\\";
					break;
				case '\n':
					out += "\\n";
					break;
				case '\r':
					out += "\\r";
					break;
				case '\t':
					out += "\\t";
					break;
				default:
					if(static_cast<unsigned char>(c) < 0x20)
						out += ' ';  // replace other control chars with space
					else
						out += c;
				}
			}
			s = out;
		};
		jsonEscape(designVersion);
		jsonEscape(designDate);
		jsonEscape(designType);
		jsonEscape(linkSpeed);
		jsonEscape(vivadoVersion);
		jsonEscape(driverVersion);

		dtcJson << "{";
		dtcJson << "\"designVersion\":\"" << designVersion << "\"";
		dtcJson << ",\"designDate\":\"" << designDate << "\"";
		dtcJson << ",\"designType\":\"" << designType << "\"";
		dtcJson << ",\"linkSpeed\":\"" << linkSpeed << "\"";
		dtcJson << ",\"vivadoVersion\":\"" << vivadoVersion << "\"";
		dtcJson << ",\"fpgaTemp\":" << std::fixed << std::setprecision(1) << fpgaTemp;
		dtcJson << ",\"deviceIndex\":" << devIndex;
		dtcJson << ",\"driverVersion\":\"" << driverVersion << "\"";
		dtcJson << "}";
	}
	catch(const std::exception& e)
	{
		std::string errMsg = e.what();
		{
			std::string eo;
			eo.reserve(errMsg.size());
			for(size_t ei = 0; ei < errMsg.size(); ++ei)
			{
				char c = errMsg[ei];
				if(c == '"')
					eo += "\\\"";
				else if(c == '\\')
					eo += "\\\\";
				else if(c == '\n')
					eo += "\\n";
				else if(c == '\r')
					eo += "\\r";
				else if(c == '\t')
					eo += "\\t";
				else if(static_cast<unsigned char>(c) < 0x20)
					eo += ' ';
				else
					eo += c;
			}
			errMsg = eo;
		}
		dtcJson.str("");
		dtcJson << "{\"error\":true,\"errorMessage\":\"" << errMsg << "\"}";
	}

	// Wrap everything in a top-level JSON object
	std::stringstream fullJson;
	fullJson << "{\"dtc\":" << dtcJson.str() << ",\"rocs\":" << jsonArray.str() << "}";

	__FE_COUT__ << result.str() << __E__;
	__SET_ARG_OUT__("Status", result.str());
	__SET_ARG_OUT__("InventoryJSON", fullJson.str());
}

//==============================================================================
// ListFirmwareDirectory
//	Lists subdirectories and files in a given path, returns JSON array.
//	Used by Firmware Manager GUI to browse firmware releases without CodeEditor.
void DTCFrontEndInterface::ListFirmwareDirectory(__ARGS__)
{
	std::string dirPath = __GET_ARG_IN__("DirectoryPath", std::string);
	__FE_COUT__ << "ListFirmwareDirectory path: " << dirPath << __E__;

	std::stringstream json;
	json << "{\"path\":\"";
	// Escape path for JSON
	for(size_t i = 0; i < dirPath.size(); ++i)
	{
		char c = dirPath[i];
		if(c == '"')
			json << "\\\"";
		else if(c == '\\')
			json << "\\\\";
		else
			json << c;
	}
	json << "\",\"entries\":[";

	DIR* dir = opendir(dirPath.c_str());
	if(!dir)
	{
		json << "],\"error\":\"Cannot open directory\"}";
		__SET_ARG_OUT__("DirectoryJSON", json.str());
		return;
	}

	bool           first = true;
	struct dirent* entry;
	while((entry = readdir(dir)) != nullptr)
	{
		std::string name = entry->d_name;
		if(name == "." || name == "..")
			continue;

		if(!first)
			json << ",";
		first = false;

		// Determine type
		bool isDir = (entry->d_type == DT_DIR);
		if(entry->d_type == DT_LNK || entry->d_type == DT_UNKNOWN)
		{
			// Resolve symlinks and unknown types with stat
			struct stat st;
			std::string fullPath = dirPath + "/" + name;
			if(stat(fullPath.c_str(), &st) == 0)
				isDir = S_ISDIR(st.st_mode);
		}

		json << "{\"name\":\"";
		for(size_t i = 0; i < name.size(); ++i)
		{
			char c = name[i];
			if(c == '"')
				json << "\\\"";
			else if(c == '\\')
				json << "\\\\";
			else
				json << c;
		}
		json << "\",\"type\":\"" << (isDir ? "dir" : "file") << "\"}";
	}
	closedir(dir);

	json << "]}";
	__SET_ARG_OUT__("DirectoryJSON", json.str());
}

//==============================================================================
// DTCStatus
//	FEMacro 'DTCStatus' generated, Oct-22-2018 03:16:46, by 'admin' using
// MacroMaker.	Macro Notes:
void DTCFrontEndInterface::WriteROC(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	DTCLib::roc_address_t address   = __GET_ARG_IN__("address", DTCLib::roc_address_t);
	DTCLib::roc_data_t    writeData = __GET_ARG_IN__("writeData", DTCLib::roc_data_t);

	__FE_COUTV__((unsigned int)address);
	__FE_COUTV__(writeData);

	__FE_COUT__ << "ROCs size = " << rocs_.size() << __E__;

	std::string result;
	bool        found = false;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;
			roc.second->writeRegister(address, writeData);

			if(result.size())
				result += ", ";
			else  //init
			{
				std::stringstream ss;
				ss << "Wrote Data " << writeData << "(0x " << std::hex
				   << (unsigned int)writeData << std::dec << ") to ROC Address "
				   << address << "(0x" << std::hex << (unsigned int)address
				   << ") for ROC(s): ";
				result = ss.str();
			}

			if(rocLinkIndex == DTC_Link_ALL || usingRocMask)
				result += "(" +
				          std::to_string(static_cast<uint8_t>(roc.second->getLinkID())) +
				          ")";
		}
	}  //end roc exec loop

	if(found)
	{
		__SET_ARG_OUT__("Result", result);
		return;
	}

	__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
	          << " not found (-1 targets only ROCs present in the configuration)!"
	          << __E__;
	__FE_SS_THROW__;
}  // end WriteROC()

//==============================================================================
void DTCFrontEndInterface::WriteExternalROCRegister(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	// macro commands section

	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;

	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	DTCLib::roc_address_t address   = __GET_ARG_IN__("address", DTCLib::roc_address_t);
	DTCLib::roc_data_t    writeData = __GET_ARG_IN__("writeData", DTCLib::roc_data_t);
	DTCLib::roc_address_t block     = __GET_ARG_IN__("block", DTCLib::roc_address_t);
	__FE_COUT__ << "block = " << std::dec << (unsigned int)block << __E__;
	__FE_COUT__ << "address = 0x" << std::hex << (unsigned int)address << std::dec
	            << __E__;
	__FE_COUT__ << "writeData = 0x" << std::hex << writeData << std::dec << __E__;

	bool acknowledge_request = false;

	std::string result;
	bool        found = false;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;
			getDTC()->WriteExtROCRegister(roc.second->getLinkID(),
			                              block,
			                              address,
			                              writeData,
			                              acknowledge_request,
			                              0);

			if(result.size())
				result += ", ";
			else  //init
			{
				std::stringstream ss;
				ss << "Wrote Data " << writeData << "(0x " << std::hex
				   << (unsigned int)writeData << std::dec << ") to ROC external Block "
				   << block << "(0x" << std::hex << (unsigned int)block << std::dec
				   << ") and Address " << address << "(0x" << std::hex
				   << (unsigned int)address << ") for ROC(s): ";
				result = ss.str();
			}

			if(rocLinkIndex == DTC_Link_ALL || usingRocMask)
				result += "(" +
				          std::to_string(static_cast<uint8_t>(roc.second->getLinkID())) +
				          ")";
		}
	}  //end roc exec loop

	if(found)
	{
		__SET_ARG_OUT__("Result", result);
		return;
	}

	__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
	          << " not found (-1 targets only ROCs present in the configuration)!"
	          << __E__;
	__FE_SS_THROW__;
}  // end WriteExternalROCRegister()

//==============================================================================
void DTCFrontEndInterface::ReadExternalROCRegister(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	DTCLib::roc_address_t address = __GET_ARG_IN__("address", DTCLib::roc_address_t);
	DTCLib::roc_address_t block   = __GET_ARG_IN__("block", DTCLib::roc_address_t);
	__FE_COUT__ << "block = " << std::dec << (unsigned int)block << __E__;
	__FE_COUT__ << "address = 0x" << std::hex << (unsigned int)address << std::dec
	            << __E__;

	// bool acknowledge_request = false;

	bool        found  = false;
	std::string result = "";
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;
			DTCLib::roc_data_t readData;

			readData = getDTC()->ReadExtROCRegister(rocLinkIndex, block, address);

			std::string readDataString = "";
			readDataString = BinaryStringMacros::binaryNumberToHexString(readData);

			if(result.size())
				result += ", ";
			else  //init
			{
				std::stringstream ss;
				ss << "Reading from ROC external Block " << block << "(0x" << std::hex
				   << (unsigned int)block << std::dec << ") and Address " << address
				   << "(0x" << std::hex << (unsigned int)address << ") for ROC(s):\n";
				result = ss.str();
			}
			if(rocLinkIndex == DTC_Link_ALL || usingRocMask)
				result += "(" +
				          std::to_string(static_cast<uint8_t>(roc.second->getLinkID())) +
				          ") ";
			result += readDataString;

			__FE_COUT__ << "readData"
			            << ": " << readDataString << __E__;
		}
	}  //end roc exec loop

	if(found)
	{
		__SET_ARG_OUT__("readData", result);
		return;
	}

	__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
	          << " not found (-1 targets only ROCs present in the configuration)!"
	          << __E__;
	__FE_SS_THROW__;
}  // end ReadExternalROCRegister()

//========================================================================
void DTCFrontEndInterface::BlockReadROC(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	// macro commands section
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;

	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	DTCLib::roc_address_t address = __GET_ARG_IN__("address", DTCLib::roc_address_t);
	uint16_t              wordCount =
	    __GET_ARG_IN__("Number Of 16-bit words to Read (Default := 8)", uint16_t, 8);
	bool incrementAddress = __GET_ARG_IN__("incrementAddress (Default := false)", bool);
	bool failOnException =
	    __GET_ARG_IN__("Fail on Exception (Default := true)", bool, true);

	__FE_COUT__ << "address = 0x" << std::hex << (unsigned int)address << std::dec
	            << __E__;
	__FE_COUT__ << "numberOfWords = " << std::dec << (unsigned int)wordCount << __E__;
	__FE_COUTV__(incrementAddress);
	__FE_COUTV__(failOnException);

	bool        found  = false;
	std::string result = "";
	std::string failedRocResults;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;
			std::vector<DTCLib::roc_data_t> readData;
			std::string                     readError;
			try
			{
				roc.second->readBlock(readData, address, wordCount, incrementAddress);
			}
			catch(const std::exception& e)
			{
				if(failOnException)
					throw;
				readError = e.what();
			}
			catch(...)
			{
				if(failOnException)
					throw;
				readError = "Unknown exception during ROC block read.";
			}

			if(readError.size())  // only with failOnException == false
			{
				__FE_COUT_WARN__
				    << "ROC block read of link " << roc.second->getLinkID()
				    << " failed, continuing with remaining ROCs: " << readError << __E__;
				if(failedRocResults.size())
					failedRocResults += ", ";
				failedRocResults +=
				    std::to_string(static_cast<uint8_t>(roc.second->getLinkID()));
				continue;
			}

			std::string readDataString = "";
			{
				for(size_t i = 0; i < readData.size(); ++i)
				{
					if(i)
						readDataString += ", ";
					if(i && i % 8 == 0)
						readDataString += "\n\t";
					readDataString +=
					    BinaryStringMacros::binaryNumberToHexString(readData[i]);
				}
			}

			if(result.size())
				result += "";
			else  //init
			{
				std::stringstream ss;
				ss << "Block Read from ROC Address " << address << "(0x" << std::hex
				   << (unsigned int)address << ") for ROC(s):\n";
				result = ss.str();
			}
			if(rocLinkIndex == DTC_Link_ALL || usingRocMask)
				result += "(" +
				          std::to_string(static_cast<uint8_t>(roc.second->getLinkID())) +
				          ") ";
			result += readDataString + "\n";

			__FE_COUT__ << "readData"
			            << ": " << readDataString << __E__;
		}
	}  //end roc exec loop

	if(found)
	{
		if(failedRocResults.size())
		{
			if(result.empty())
				result = "no ROC read successfully\n";
			result += "Failed ROC(s): " + failedRocResults;
		}
		__SET_ARG_OUT__("readData", result);
		return;
	}

	__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
	          << " not found (-1 targets only ROCs present in the configuration)!"
	          << __E__;
	__FE_SS_THROW__;

}  // end BlockReadROC()

//========================================================================
void DTCFrontEndInterface::BlockWriteROC(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	// macro commands section
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;

	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	DTCLib::roc_address_t address     = __GET_ARG_IN__("address", DTCLib::roc_address_t);
	std::string           writeDataIn = __GET_ARG_IN__(
	    "writeData (CSV-literal or CSV-filename of 16-bit words, or keyword + parameter "
	    "'AUTOGENERATE count')",
	    std::string);
	bool incrementAddress = __GET_ARG_IN__("incrementAddress (Default = false)", bool);
	bool requestAck       = __GET_ARG_IN__("requestAck (Default = false)", bool);
	std::vector<DTCLib::roc_data_t> writeData;

	__FE_COUT__ << "address = 0x" << std::hex << (unsigned int)address << std::dec
	            << __E__;
	__FE_COUTV__(incrementAddress);
	__FE_COUTV__(requestAck);

	if(writeDataIn.find("AUTOGENERATE") != std::string::npos)
	{
		__FE_COUT__ << "Auto-generating ROC write block data... 2nd argument is count."
		            << __E__;
		std::vector<std::string> split = StringMacros::getVectorFromString(
		    writeDataIn, {',', '|', '&', ' '} /* delimeters */);
		__FE_COUTV__(StringMacros::vectorToString(split));
		if(split.size() != 2)
		{
			__FE_SS__ << "Illegal ROC write block auto-generate parameters found: "
			          << writeDataIn << __E__
			          << "Must be 'AUTOGENERATE <count>' where count is a number."
			          << __E__;
			__FE_SS_THROW__;
		}
		uint16_t count;
		StringMacros::getNumber(split[1], count);
		__FE_COUTV__(count);
		//generate incrementing counter data
		for(uint16_t i = 0; i < count; ++i)
			writeData.push_back(i);
	}
	else if(writeDataIn.find(',') == std::string::npos)
	{
		__FE_COUT__ << "Assuming write data is a CSV filename (because no comma found): "
		            << writeDataIn << __E__;
		FILE* fp = fopen(writeDataIn.c_str(), "r");
		if(fp)
		{
			fseek(fp, 0, SEEK_END);
			const unsigned long fileSize = ftell(fp);
			size_t              readSize;
			writeDataIn.resize(fileSize);
			rewind(fp);
			if((readSize = fread(&writeDataIn[0], 1, fileSize, fp)) != fileSize)
			{
				__FE_SS__ << "CSV filename (because no comma found) could not be read! "
				             "Wrong byte count returned: readSize="
				          << readSize << " vs fileSize=" << fileSize << __E__;
				__FE_SS_THROW__;
			}

			fclose(fp);
		}
		else
		{
			__FE_SS__ << "CSV filename (because no comma found) was not founnd: "
			          << writeDataIn << __E__;
			__FE_SS_THROW__;
		}
	}  //end CSV file handling
	else  //literal
	{
		__FE_COUT__ << "CSV literal: " << writeDataIn << __E__;
		std::vector<std::string> writeDataStrings =
		    StringMacros::getVectorFromString(writeDataIn);
		for(auto& writeDataString : writeDataStrings)
		{
			DTCLib::roc_data_t number;
			StringMacros::getNumber(writeDataString, number);
			writeData.push_back(number);
		}
	}

	__FE_COUTV__(StringMacros::vectorToString(writeData));
	__FE_COUT__ << "numberOfWords = " << std::dec << (unsigned int)writeData.size()
	            << __E__;

	bool        found  = false;
	std::string result = "";
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;
			roc.second->writeBlock(writeData, address, incrementAddress, requestAck);

			// for(auto &argOut:argsOut)
			std::stringstream oss;
			oss << "Wrote " << writeData.size() << " words to address 0x" << std::hex
			    << address
			    << ", incrementingAddress=" << (incrementAddress ? "TRUE" : "FALSE")
			    << ", requestAck=" << (requestAck ? "TRUE" : "FALSE") << __E__;

			if(result.size())
				result += "\n";
			if(rocLinkIndex == DTC_Link_ALL || usingRocMask)
				result += "(" +
				          std::to_string(static_cast<uint8_t>(roc.second->getLinkID())) +
				          ") ";
			result += oss.str();
			__FE_COUT__ << oss.str();
		}
	}  //end roc exec loop

	if(found)
	{
		__SET_ARG_OUT__("Status", result);
		return;
	}

	__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
	          << " not found (-1 targets only ROCs present in the configuration)!"
	          << __E__;
	__FE_SS_THROW__;

}  // end BlockWriteROC()

//========================================================================
void DTCFrontEndInterface::DTCHighRateBlockCheck(__ARGS__)
{
	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	unsigned int loops       = __GET_ARG_IN__("loops", unsigned int);
	unsigned int baseAddress = __GET_ARG_IN__("baseAddress", unsigned int);
	unsigned int correctRegisterValue0 =
	    __GET_ARG_IN__("correctRegisterValue0", unsigned int);
	unsigned int correctRegisterValue1 =
	    __GET_ARG_IN__("correctRegisterValue1", unsigned int);

	__FE_COUTV__(loops);
	__FE_COUTV__(baseAddress);
	__FE_COUTV__(correctRegisterValue0);
	__FE_COUTV__(correctRegisterValue1);

	bool found = false;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;

			roc.second->highRateBlockCheck(
			    loops, baseAddress, correctRegisterValue0, correctRegisterValue1);
		}
	}  //end roc exec loop

	if(!found)
	{
		__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
		          << " not found (-1 targets only ROCs present in the configuration)!"
		          << __E__;
		__FE_SS_THROW__;
	}

}  // end DTCHighRateBlockCheck()

//========================================================================
void DTCFrontEndInterface::DTCHighRateDCSCheck(__ARGS__)
{
	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	unsigned int loops       = __GET_ARG_IN__("loops", unsigned int);
	unsigned int baseAddress = __GET_ARG_IN__("baseAddress", unsigned int);
	unsigned int correctRegisterValue0 =
	    __GET_ARG_IN__("correctRegisterValue0", unsigned int);
	unsigned int correctRegisterValue1 =
	    __GET_ARG_IN__("correctRegisterValue1", unsigned int);

	__FE_COUTV__(loops);
	__FE_COUTV__(baseAddress);
	__FE_COUTV__(correctRegisterValue0);
	__FE_COUTV__(correctRegisterValue1);

	bool found = false;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUTT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			             << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			             << __E__;
		else
			__FE_COUTT__ << "Found link ID " << roc.second->getLinkID() << " looking for "
			             << rocLinkIndex << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			found = true;
			__FE_COUTT__ << "Doing " << roc.second->getLinkID() << __E__;
			roc.second->highRateCheck(
			    loops, baseAddress, correctRegisterValue0, correctRegisterValue1);
		}
	}  //end roc exec loop

	if(!found)
	{
		__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
		          << " not found (-1 targets only ROCs present in the configuration)!"
		          << __E__;
		__FE_SS_THROW__;
	}

}  // end DTCHighRateDCSCheck()

//========================================================================
void DTCFrontEndInterface::ResetLossOfLockCounter(__ARGS__)
{
	// write anything to reset
	// 0x93c8 is RX CDR Unlock counter (32-bit)
	getDTC()->ClearRXCDRUnlockCount(DTCLib::DTC_Link_ID::DTC_Link_CFO);
	// registerWrite(0x93c8, 0);

	// now check
	// uint32_t readData = registerRead(0x93c8);

	// char readDataStr[100];
	// sprintf(readDataStr, "%d", readData);
	// __SET_ARG_OUT__("Upstream Rx Lock Loss Count", readDataStr);
	__SET_ARG_OUT__("Upstream Rx Lock Loss Count",
	                getDTC()->FormatRXCDRUnlockCountCFOLink());
}  // end ResetLossOfLockCounter()

//========================================================================
void DTCFrontEndInterface::SpyBuffer(__ARGS__)
{
	auto* device = getDTC()->GetDevice();
	__SS__ << "Triggered spy dump of DAQ DMA buffers:" << __E__;
	device->spy(DTC_DMA_Engine_DAQ,
	            3 /* for once */ | 8 /* for wide view */ | (1 << 28) /* force spy */,
	            ss);

	__COUT_MULTI_LBL__(0, ss.str(), "spy");
	__SET_ARG_OUT__("Result", ss.str());
}  // end SpyBuffer()

//========================================================================
void DTCFrontEndInterface::ReleaseAllDAQBuffers(__ARGS__)
{
	getDTC()->ReleaseAllBuffers(DTC_DMA_Engine_DAQ);
	__SET_ARG_OUT__("Result", "ReleaseAllBuffers(DTC_DMA_Engine_DAQ) called.");
}  // end ReleaseAllDAQBuffers()

//========================================================================
void DTCFrontEndInterface::GetLinkLockStatus(__ARGS__)
{
	std::stringstream outss;
	outss << getDTC()->FormatRXCDRLockStatus() << "\n\n" << getDTC()->FormatLinkEnable();
	__SET_ARG_OUT__("Lock Status", "\n" + outss.str());
}  // end GetLinkLockStatus()

//========================================================================
void DTCFrontEndInterface::WriteDTC(__ARGS__)
{
	// FIXME: Add optional validation, defaulted to true
	uint32_t   address   = __GET_ARG_IN__("address", uint32_t);
	uint32_t   writeData = __GET_ARG_IN__("writeData", uint32_t);
	const bool validate  = __GET_ARG_IN__("Do validation (Default := true)", bool, true);
	__FE_COUTV__((unsigned int)address);
	__FE_COUTV__((unsigned int)writeData);
	__FE_COUTV__(validate);

	int           errorCode(0);
	uint32_t      readData(0);
	constexpr int timeout_ms(100);  // for direct writes

	if(validate)
		readData = getDTC()->WriteRegister_(writeData, address);
	else
		errorCode = getDevice()->write_register(address, timeout_ms, writeData);
	if(errorCode != 0)
	{
		__FE_SS__ << "Error writing register 0x" << std::hex << std::setfill('0')
		          << std::setw(4) << address << ". Error code = " << errorCode
		          << " readData (if validated) = " << readData;
		__SS_THROW__;
	}

	std::stringstream ss;
	ss << "Wrote " << std::dec << writeData << " 0x" << std::hex << std::setfill('0')
	   << std::setw(8) << writeData << " to address 0x" << std::setw(4) << address << ".";
	__SET_ARG_OUT__("Status", ss.str());  // readDataStr);
}  // end WriteDTC()

//========================================================================
void DTCFrontEndInterface::ReadDTC(__ARGS__)
{
	uint32_t address = __GET_ARG_IN__("address", uint32_t);
	__FE_COUTV__((unsigned int)address);
	uint32_t readData;

	int errorCode = getDevice()->read_register(address, 100, &readData);
	if(errorCode != 0)
	{
		__FE_SS__ << "Error reading register 0x" << std::hex << address << " "
		          << errorCode;
		__SS_THROW__;
	}

	// converted to dec and hex display in FEVInterfacesManager handling of FE Macros
	std::stringstream ss;
	ss << "Read " << std::dec << readData << " 0x" << std::hex << std::setfill('0')
	   << std::setw(8) << readData << " from address 0x" << std::setw(4) << address
	   << ".";
	__SET_ARG_OUT__("readData", ss.str());  // readDataStr);
}  // end ReadDTC()

//========================================================================
void DTCFrontEndInterface::SetCFOEventModeRequiredMask(__ARGS__)
{
	uint32_t eventModeRequiredMask =
	    __GET_ARG_IN__("Event Mode Required Mask (Default := 0)", uint32_t, 0);
	__FE_COUTV__(eventModeRequiredMask);

	getDTC()->SetCFOEventModeRequiredMask(eventModeRequiredMask);

	std::stringstream ss;
	ss << "Set Event Mode Required Mask to 0x" << std::hex << std::setfill('0')
	   << std::setw(8) << eventModeRequiredMask << ".";
	__SET_ARG_OUT__("Result", ss.str());
}  // end SetCFOEventModeRequiredMask()

//========================================================================
void DTCFrontEndInterface::ReadCFOEventModeRequiredMask(__ARGS__)
{
	const uint32_t eventModeRequiredMask = getDTC()->ReadCFOEventModeRequiredMask();

	std::stringstream ss;
	ss << "Event Mode Required Mask: " << std::dec << eventModeRequiredMask << " (0x"
	   << std::hex << std::setfill('0') << std::setw(8) << eventModeRequiredMask << ")";
	__SET_ARG_OUT__("Event Mode Required Mask", ss.str());
}  // end ReadCFOEventModeRequiredMask()

//========================================================================
void DTCFrontEndInterface::RunROCFEMacro(__ARGS__)
{
	//	std::string feMacroName = __GET_ARG_IN__("ROC_FEMacroName", std::string);
	//	std::string rocUID = __GET_ARG_IN__("ROC_UID", std::string);
	//
	//	__FE_COUTV__(feMacroName);
	//	__FE_COUTV__(rocUID);

	auto feMacroIt = rocFEMacroMap_.find(feMacroStruct.feMacroName_);
	if(feMacroIt == rocFEMacroMap_.end())
	{
		__FE_SS__ << "Fatal error - ROC FE Macro name '" << feMacroStruct.feMacroName_
		          << "' not found in DTC's map!" << __E__;
		__FE_SS_THROW__;
	}

	const std::string& rocUID         = feMacroIt->second.first;
	const std::string& rocFEMacroName = feMacroIt->second.second;
	__SET_PCT_DONE__(0);

	if(rocUID == "")
	{
		__FE_COUT__ << "Using ROC Link Index parameter to define ROC target" << __E__;

		uint32_t rocLinkIndexVal = __GET_ARG_IN__(
		    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := "
		    "all)",
		    uint32_t,
		    -1 /* all configured ROCs */);
		bool usingRocMask = false;
		if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
		{
			usingRocMask = true;
			__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
			            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
		}

		DTCLib::DTC_Link_ID rocLinkIndex =
		    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
		__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
		__FE_COUTV__(usingRocMask);
		__FE_COUTV__(rocLinkIndex);

		//remove ROC index from input args (since not in official Macro registration)
		std::vector<ots::FEVInterface::frontEndMacroArg_t> inputArgs_inst;
		for(size_t i = 1; i < argsIn.size(); ++i)
			inputArgs_inst.push_back(argsIn[i]);

		FEVInterface::frontEndMacroConstArgs_t inputArgs = inputArgs_inst;

		// Capture each ROC result while running one complete ROC at a time.
		struct RocMacroLaunchResult
		{
			DTCLib::DTC_Link_ID                                linkID;
			ROCCoreVInterface*                                 roc;
			std::vector<ots::FEVInterface::frontEndMacroArg_t> outputArgs;
			std::string                                        error;
		};

		// Collect targets, then execute them in ascending hardware link order.
		std::vector<RocMacroLaunchResult> selectedRocs;
		for(auto& roc : rocs_)
		{
			if(usingRocMask)
				__FE_COUT__ << "0x" << std::hex
				            << (1 << (int(roc.second->getLinkID()) * 4))
				            << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
				            << __E__;

			if((!usingRocMask &&  //use ROC index
			    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
			     roc.second->getLinkID() == rocLinkIndex)) ||
			   (usingRocMask &&  //use ROC mask
			    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
			{
				__FE_COUTV__(rocFEMacroName);
				__FE_COUTV__(roc.second->getLinkID());

				selectedRocs.push_back(
				    {roc.second->getLinkID(), roc.second.get(), {}, ""});

				for(size_t i = 1; i < argsOut.size(); ++i)
					selectedRocs.back().outputArgs.push_back(
					    make_pair(argsOut[i].first, ""));

				if(!usingRocMask && rocLinkIndex != DTCLib::DTC_Link_ID::DTC_Link_ALL)
					break;  //done with target ROC
			}  //end ROC match
		}  //end ROC FEMacro launch loop

		if(selectedRocs.empty())
		{
			__FE_SS__ << "Fatal error - Target ROC or Mask '" << int(rocLinkIndexVal)
			          << " (0x" << std::hex << rocLinkIndexVal
			          << ")' not found in DTC's instantiated ROCs (make sure your ROC is "
			             "enabled)! Here is the list of "
			             "enabled ROC links: ";
			int i = 0;
			for(auto& roc : rocs_)
				ss << (i++ ? ", " : "") << roc.second->getLinkID();
			ss << __E__;
			__FE_SS_THROW__;
		}

		for(auto& argOut : argsOut)
			if(argOut.first !=
			   PLOTLY_PLOT /* defined at FEVinterface.h */)  //leave built-in arg as DEFAULT
				argOut.second = "";

		std::sort(selectedRocs.begin(),
		          selectedRocs.end(),
		          [](const auto& a, const auto& b) { return a.linkID < b.linkID; });
		for(size_t rocIndex = 0; rocIndex < selectedRocs.size(); ++rocIndex)
		{
			auto& selectedRoc = selectedRocs[rocIndex];
			__COUT__ << "ROC FE Macro start. rocLink=" << selectedRoc.linkID
			         << " macro=" << rocFEMacroName << __E__;
			// On an exception, record the error for this ROC and continue with the
			// remaining ROCs; the per-link outcome is reported in the Link Summary
			// output, and an exception is thrown only if every targeted ROC failed.
			try
			{
				selectedRoc.roc->runSelfFrontEndMacro(
				    rocFEMacroName,
				    inputArgs,
				    selectedRoc.outputArgs,
				    [this, rocIndex, total = selectedRocs.size()](unsigned int percent) {
					    __SET_PCT_DONE__(
					        std::min<size_t>(99, (100 * rocIndex + percent) / total));
				    });
			}
			catch(const std::exception& e)
			{
				selectedRoc.error = e.what();
			}
			catch(...)
			{
				selectedRoc.error = "Unknown exception while running ROC FE Macro.";
			}

			if(selectedRoc.error.empty())
				__COUT__ << "ROC FE Macro done. rocLink=" << selectedRoc.linkID
				         << " macro=" << rocFEMacroName << __E__;
			else
				__FE_COUT_WARN__
				    << "ROC FE Macro '" << rocFEMacroName << "' failed for ROC link "
				    << selectedRoc.linkID
				    << " - continuing with remaining ROCs. Here was the error: "
				    << selectedRoc.error << __E__;
		}

		// Build per-link summary
		size_t            okCount = 0;
		std::string       okLinks, failedLinks;
		std::stringstream linkSummary;
		for(const auto& selectedRoc : selectedRocs)
		{
			std::string linkStr = std::to_string(selectedRoc.linkID);
			if(selectedRoc.error.empty())
			{
				++okCount;
				okLinks += (okLinks.size() ? ", " : "") + linkStr;
				linkSummary << "\nLink " << linkStr << ": OK";
			}
			else
			{
				failedLinks += (failedLinks.size() ? ", " : "") + linkStr;
				linkSummary << "\nLink " << linkStr << ": FAILED - "
				            << firstLineOf(selectedRoc.error);
			}
		}

		if(okCount == 0)  // every targeted ROC failed
		{
			__FE_SS__ << "ROC FE Macro '" << rocFEMacroName
			          << "' failed for all targeted ROC link(s) " << failedLinks << ":"
			          << __E__;
			for(const auto& selectedRoc : selectedRocs)
				ss << "\n\nLink " << selectedRoc.linkID << ": " << selectedRoc.error;
			__FE_SS_THROW__;
		}

		if(okCount != selectedRocs.size())
			__FE_COUT_WARN__ << "ROC FE Macro '" << rocFEMacroName
			                 << "' failed for ROC link(s) " << failedLinks
			                 << "; OK for ROC link(s) " << okLinks << __E__;

		// Merge per-ROC outputs (of the ROCs that succeeded) after sequential
		// execution, keeping the original CSV/array formatting expected by the FE
		// Macro response. Array notation depends on the number of targeted ROCs, so
		// the format does not change based on which ROCs failed.
		bool   arrayNotation = selectedRocs.size() > 1;
		size_t mergedCount   = 0;
		for(size_t rocIndex = 0; rocIndex < selectedRocs.size(); ++rocIndex)
		{
			const auto& selectedRoc = selectedRocs[rocIndex];
			if(!selectedRoc.error.empty())
				continue;  // failed ROC has no outputs to merge

			bool found = mergedCount != 0;

			if(!found && arrayNotation)
				argsOut[0].second =
				    "[" + argsOut[0].second;  //add leading bracket for array notation
			argsOut[0].second +=              //add new value
			    (found ? ", " : "") + std::to_string(selectedRoc.linkID);
			__FE_COUTT__ << argsOut[0].first << ": " << argsOut[0].second << __E__;

			for(size_t i = 1; i < argsOut.size() && i - 1 < selectedRoc.outputArgs.size();
			    ++i)
			{
				if(argsOut[i].first == ROC_LINK_SUMMARY_ARG)
					continue;  // filled below

				if(!found && arrayNotation)
					argsOut[i].second =
					    "[" + argsOut[i].second;  //add leading bracket for array notation
				argsOut[i].second +=              //add new value
				    (found ? ", " : "") + selectedRoc.outputArgs[i - 1].second;
				__FE_COUTT__ << argsOut[i].first << ": " << argsOut[i].second << __E__;
			}

			++mergedCount;
		}

		//finalize array notation for output args
		if(arrayNotation)
		{
			for(auto& argOut : argsOut)
				if(argOut.first != PLOTLY_PLOT /* defined at FEVinterface.h */
				   &&                          //leave built-in arg as DEFAULT
				   argOut.first != ROC_LINK_SUMMARY_ARG)
					argOut.second += "]";  //add trailing bracket for array notation
		}

		__SET_ARG_OUT__(ROC_LINK_SUMMARY_ARG,
		                std::to_string(okCount) + " of " +
		                    std::to_string(selectedRocs.size()) + " ROC(s) OK." +
		                    linkSummary.str());
	}
	else  //individual target defined by feMacroIt pair
	{
		__FE_COUTV__(rocUID);
		__FE_COUTV__(rocFEMacroName);

		auto rocIt = rocs_.find(rocUID);
		if(rocIt == rocs_.end())
		{
			__FE_SS__ << "Fatal error - ROC name '" << rocUID
			          << "' not found in DTC's map!" << __E__;
			__FE_SS_THROW__;
		}

		rocIt->second->runSelfFrontEndMacro(
		    rocFEMacroName, argsIn, argsOut, [this](unsigned int percent) {
			    __SET_PCT_DONE__(std::min(99u, percent));
		    });
	}

	__SET_PCT_DONE__(100);
}  // end RunROCFEMacro()

//========================================================================
void DTCFrontEndInterface::SetupROCs(__ARGS__)
{
	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(rocs_.size());

	// ROC Setup only writes DTC link registers, so an explicit link or mask acts on the
	// DTC link whether or not a ROC is configured there; only -1 uses the configured ROCs.
	std::set<DTCLib::DTC_Link_ID> targetLinks;
	if(rocLinkIndexVal == uint32_t(-1))
	{
		for(auto& roc : rocs_)
			targetLinks.insert(roc.second->getLinkID());
		if(targetLinks.empty())
		{
			__FE_SS__
			    << "Target -1 selects the links of configured ROCs, but this DTC has "
			       "no ROCs configured. Give an explicit ROC link 0-5 or a mask."
			    << __E__;
			__FE_SS_THROW__;
		}
	}
	else if(rocLinkIndexVal > 5)  //use ROC mask
	{
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
		for(auto link : DTCLib::DTC_ROC_Links)
			if((1 << (int(link) * 4)) & rocLinkIndexVal)
				targetLinks.insert(link);
		if(targetLinks.empty())
		{
			__FE_SS__
			    << "Target ROC Mask 0x" << std::hex << rocLinkIndexVal
			    << " selects no ROC link (use bits 0, 4, 8, 12, 16, 20 for links 0-5)!"
			    << __E__;
			__FE_SS_THROW__;
		}
	}
	else  //use ROC index
		targetLinks.insert(DTCLib::DTC_Link_ID(rocLinkIndexVal));

	bool reportLinkNumbers = rocLinkIndexVal == uint32_t(-1) || rocLinkIndexVal > 5;

	std::string result         = "";
	std::string setupRocResult = "";
	for(auto link : targetLinks)
	{
		__FE_COUTT__ << "Doing " << link << __E__;

		setupRocResult = SetupROCs(
		    link,
		    __GET_ARG_IN__("Set Link RX/TX Enable (Default := false)", bool, false),
		    __GET_ARG_IN__("Set Link Timing Enable (Default := false)", bool, false),
		    __GET_ARG_IN__("Set ROC Emulation Enable (Default := false)", bool, false),
		    DTCLib::DTC_ROC_Emulation_Type(
		        __GET_ARG_IN__("ROC Emulation Type (Default = 0: Internal, 1: "
		                       "Fiber-Loopback, 2: External)",
		                       uint8_t,
		                       0 /* internal */)),
		    __GET_ARG_IN__("ROC generated Data Payload fragment packet count (11-bits, "
		                   "Default := 16)",
		                   uint32_t,
		                   16),
		    __GET_ARG_IN__(
		        "Block Null Heartbeats to ALL ROCs (Default := false)", bool, false),
		    __GET_ARG_IN__("Resequence Non-null Events for ALL ROCs (Default := false)",
		                   bool,
		                   false),
		    __GET_ARG_IN__("Set Auto-Gen DRP per ROC (Default := false)", bool, false),
		    __GET_ARG_IN__("Set ROC as DCS-only (Default := false)", bool, false));

		if(result.size())
			result += ", ";
		if(reportLinkNumbers)
			result += "(" + std::to_string(static_cast<uint8_t>(link)) + ")";
		__FE_COUTV__(setupRocResult);
	}  //end link exec loop

	result += "\n" + setupRocResult;  // always overwrite with last result

	__SET_ARG_OUT__("Result", result);
}  // end SetupROCs()

//========================================================================
std::string DTCFrontEndInterface::SetupROCs(
    DTCLib::DTC_Link_ID            rocLinkIndex,
    bool                           rocRxTxEnable,
    bool                           rocTimingEnable,
    bool                           rocEmulationEnable,
    DTCLib::DTC_ROC_Emulation_Type rocEmulationType,
    uint32_t                       size,
    bool                           blockNullHeartbeats,
    bool                           resequenceNonNullEvents,
    bool                           autoGenDRPPerROC,
    std::optional<bool>            dcsOnlyLink)
{
	__FE_COUTV__(rocLinkIndex);
	__FE_COUTV__(rocRxTxEnable);
	__FE_COUTV__(rocTimingEnable);
	__FE_COUTV__(rocEmulationEnable);
	__FE_COUTV__(dcsOnlyLink.value_or(false));

	if(rocLinkIndex > 5 && rocLinkIndex != DTC_Link_ID(-1))
	{
		__FE_SS__ << "Illegal Target ROC input: " << rocLinkIndex << __E__;
		__FE_SS_THROW__;
	}

	// DCS-only on: set the DCS-only bit together with RX/TX enable (one write) before
	//	anything else enables the link, so it never gets data requests (safe during a run)
	if(dcsOnlyLink.value_or(false))
		setDCSOnlyLinks(rocLinkIndex, true);

	for(DTC_Link_ID link =
	        (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(0) : rocLinkIndex);
	    link <= (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(5) : rocLinkIndex);
	    ++link)
	{
		if(rocRxTxEnable ||
		   dcsOnlyLink.value_or(false))  // a DCS-only link needs RX/TX for DCS
			getDTC()->EnableLink(link);
		else
			getDTC()->DisableLink(link);
	}

	if(rocTimingEnable)
		getDTC()->SetCFO40MHzClockMarkerEnable(
		    rocLinkIndex < 6 ? DTC_ROC_Links[rocLinkIndex] : DTC_Link_ALL, true);
	else
		getDTC()->SetCFO40MHzClockMarkerEnable(
		    rocLinkIndex < 6 ? DTC_ROC_Links[rocLinkIndex] : DTC_Link_ALL, false);

	__FE_COUTV__(rocEmulationType);

	for(DTC_Link_ID link =
	        (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(0) : rocLinkIndex);
	    link <= (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(5) : rocLinkIndex);
	    ++link)
	{
		if(rocEmulationEnable)
			getDTC()->EnableROCEmulator(link, rocEmulationType);
		else
			getDTC()->DisableROCEmulator(link, rocEmulationType);
	}

	// To change the size of the event, need to write to each ROC emulator
	// 0x91B0 (b0-10 roc0, b16-26 roc1), 0x91B4 (b0-10 roc2, b16-26 roc3), 0x91B8 (b0-10
	// roc4, b16-26 roc5)

	uint32_t wsize = size & 0x07FF;  // only allow 11 bits

	__FE_COUTV__((unsigned int)size);
	__FE_COUTV__((unsigned int)wsize);
	if(size != wsize)
	{
		__FE_SS__
		    << "Out-of-range write emulated ROC Data Payload packet count specified: "
		    << size << ". The field size is 11-bits, which would truncate value to "
		    << wsize << __E__;
		__FE_SS_THROW__;
	}

	for(DTC_Link_ID link =
	        (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(0) : rocLinkIndex);
	    link <= (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(5) : rocLinkIndex);
	    ++link)
		getDTC()->SetROCEmulationNumPackets(rocLinkIndex, wsize);

	// Set Block Null Heartbeats and Resequence Non-null Events (one bit for all ROCs)
	getDTC()->SetBlockNullHeartbeatsToROC(blockNullHeartbeats);
	getDTC()->SetResequenceNonNullEvents(resequenceNonNullEvents);

	// Set per-ROC Auto-Gen DRP (bits [21:16] of 0x9114)
	__FE_COUTV__(autoGenDRPPerROC);
	if(autoGenDRPPerROC)
		getDTC()->DisableAutogenDRP();

	for(DTC_Link_ID link =
	        (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(0) : rocLinkIndex);
	    link <= (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(5) : rocLinkIndex);
	    ++link)
		getDTC()->SetAutoGenDRPPerLink(link, autoGenDRPPerROC);

	// DCS-only off: clear the bit last, after RX/TX enable was set as requested above,
	//	so a link that is being disabled does not get data requests first
	if(dcsOnlyLink.has_value() && !*dcsOnlyLink)
		setDCSOnlyLinks(rocLinkIndex, false);

	return getDTC()->FormattedRegDump(0, getDTC()->formattedROCEmulationFunctions_);

}  // end SetEmulatedROCEventFragmentSize()

//========================================================================
// setDCSOnlyLinks
//	Set or clear DCS-only mode (bits [31:26] of 0x9114) of one ROC link, or all ROC links (-1).
//	A DCS-only link only carries DCS requests and replies: no heartbeats, markers or data
//	requests, and the readout does not wait for that ROC. Setting it also sets RX/TX
//	enable in the same write. Each change is read back.
void DTCFrontEndInterface::setDCSOnlyLinks(DTCLib::DTC_Link_ID rocLinkIndex, bool dcsOnly)
{
	for(DTC_Link_ID link =
	        (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(0) : rocLinkIndex);
	    link <= (rocLinkIndex == DTC_Link_ID(-1) ? DTC_Link_ID(5) : rocLinkIndex);
	    ++link)
	{
		if(getDTC()->ReadDCSOnlyLink(link) == dcsOnly)
			continue;  // already as requested

		__FE_COUT__ << (dcsOnly ? "Setting" : "Clearing") << " DCS-only mode of ROC link "
		            << link << __E__;
		getDTC()->SetDCSOnlyLink(link, dcsOnly);

		bool dcsOnlyReadBack = getDTC()->ReadDCSOnlyLink(link);
		if(dcsOnlyReadBack != dcsOnly)
		{
			__FE_SS__ << "The DCS-only bit of ROC link " << link << " reads back "
			          << (dcsOnlyReadBack ? "set" : "clear") << " after it was "
			          << (dcsOnly ? "set" : "cleared")
			          << ". Does the DTC firmware have the DCS-only mode?" << __E__;
			__FE_SS_THROW__;
		}
	}
}  // end setDCSOnlyLinks()

//========================================================================
void DTCFrontEndInterface::configureHardwareDevMode(__ARGS__)
{ configureHardwareDevMode(); }  // end configureHardwareDevMode()

//========================================================================
std::string DTCFrontEndInterface::getCFORTFSettingsStatusAndErrors()
{
	auto               dtc = getDTC();
	std::ostringstream o;

	auto        jaSelect = dtc->ReadJitterAttenuatorSelect().to_ulong();
	std::string jaSource =
	    jaSelect == 0 ? "Internal CFO" : (jaSelect == 1 ? "RJ45" : "Timing Card");
	int  edgeMode   = dtc->ReadExternalCFOSampleEdgeMode(std::nullopt);
	bool cfoEmMode  = dtc->ReadCFOEmulationMode();
	bool cfoCDRLock = dtc->ReadSERDESRXCDRLock(DTCLib::DTC_Link_CFO);

	uint32_t cfoErr      = dtc->ReadCFOLinkErrorRegister();
	int      measuredPos = dtc->ReadCFOMeasuredMarkerPosition(cfoErr);
	int      impliedPos  = dtc->ReadCFOImpliedMarkerOffset(cfoErr);

	uint32_t rtfHist   = dtc->ReadRTFHistIdelay();
	bool     saturated = (rtfHist >> 10) & 1;
	uint32_t satBin    = (rtfHist >> 7) & 0x7;

	uint32_t cdcDiag        = dtc->ReadCFOCDCDiag();
	uint32_t parityMismatch = (cdcDiag >> 16) & 0xFFFF;
	uint32_t batchSlip      = cdcDiag & 0xFFFF;

	o << "=== CFO/RTF Settings & Status ==="
	  << "\n";
	std::string edgeModeStr =
	    ((edgeMode & 1) == 0   ? "posedge"
	     : (edgeMode & 1) == 1 ? "negedge"
	     : edgeMode == 2
	         ? "auto"  //as of July 2026, bit-1 is not used in the DTC firmware!
	         : ("unknown(" + std::to_string(edgeMode) + ")"));
	std::string punchEdge    = (dtc->ReadRTFPunchedClockEdge() ? "posedge" : "negedge");
	std::string markerPosStr = measuredPos == 7 ? "invalid" : std::to_string(impliedPos);
	std::string satBinStr =
	    (saturated && satBin != 7 ? std::to_string(satBin)
	                              : (satBin == 7 ? "invalid" : "N/A"));
	const int col1w = 22;
	const int col2w = 18;
	o << "  CFO Emulation Mode:     " << std::left << std::setw(col1w)
	  << (cfoEmMode ? "ON" : "OFF") << std::setw(col2w) << "JA Source:" << jaSource
	  << "\n";
	o << "  CFO-RTF/PunchClk Edge:  " << std::left << std::setw(col1w)
	  << (edgeModeStr + "/" + punchEdge) << std::setw(col2w)
	  << "CFO CDR Lock:" << (cfoCDRLock ? "LOCKED" : "Not Locked") << "\n";
	o << "  CFO Marker Pos:         " << std::left << std::setw(col1w)
	  << (std::to_string(measuredPos) + " ==> " + markerPosStr) << std::setw(col2w)
	  << "Perm Offset:" << dtc->ReadCFOSamplePermanentOffset(cfoErr) << "\n";
	o << "  RTF Hist Sat Bin:       " << std::left << std::setw(col1w)
	  << (satBinStr + " Saturated: " + (saturated ? "YES" : "NO")) << std::setw(col2w)
	  << "Rx Clock Markers:" << dtc->ReadCFOTXClockMarkerCountLink6() << "\n";
	{
		uint32_t eventModeRequiredMask = dtc->ReadCFOEventModeRequiredMask();
		o << "  Event Mode Req Mask:    ";
		if(eventModeRequiredMask)
			o << "0x" << std::right << std::hex << std::setfill('0') << std::setw(8)
			  << eventModeRequiredMask << std::dec << std::setfill(' ') << std::left;
		else
			o << "NOT set";
		o << "\n";
	}
	o << std::right;

	o << "\n=== CFO Interface Errors ==="
	  << "\n";
	o << "  ErrFlag:  RTFPhase RTFMarker TxMarkers Rx-to-Tx |  CDR  JA    JA-Rec "
	     "JA-Ext\n";
	o << "  Sticky:     "
	  << "[" << (dtc->ReadCFORTF40MHzPhaseShiftError(cfoErr) ? "x" : " ") << "]      "
	  << "[" << (dtc->ReadCFOIllegalMarkerTimingError(cfoErr) ? "x" : " ") << "]       "
	  << "[" << (dtc->ReadCFOEventStartMarkerTxError(cfoErr) ? "x" : " ") << ":"
	  << (dtc->ReadCFOClockMarkerTxError(cfoErr) ? "x" : " ") << "]     "
	  << "[" << (dtc->ReadCFORxToTxDataCorruptionError(cfoErr) ? "x" : " ") << "]    ";
	o << "|  " << dtc->ReadRXCDRUnlockCount(DTCLib::DTC_Link_CFO) << "     "
	  << dtc->ReadJitterAttenuatorUnlockCount() << "     "
	  << dtc->ReadJitterAttenuatorRecoveredClockLOSCount() << "      "
	  << dtc->ReadJitterAttenuatorExternalClockLOSCount() << "\n";

	o << "            EvtStart  40MHz  Parity  BatchSlip\n";
	o << "  Count:       " << dtc->ReadRXCFOLinkEventStartCharacterErrorCount()
	  << "      " << dtc->ReadRXCFOLink40MHzCharacterErrorCount() << "       "
	  << parityMismatch << "       " << batchSlip << "\n";

	return o.str();
}  //end getCFORTFSettingsStatusAndErrors()

//========================================================================
void DTCFrontEndInterface::DTCCounters(__ARGS__)
{
	auto dtc = getDTC();

	std::ostringstream protocol;

	protocol << getDTC()->FormattedRegDump(
	    130,
	    {[dtc] { return dtc->FormatTXEventWindowMarkerCountLink(DTCLib::DTC_Link_CFO); },
	     [dtc] { return dtc->FormatTXHeartbeatPacketCountLink(DTCLib::DTC_Link_CFO); }});
	protocol << "\n" << getCFORTFSettingsStatusAndErrors();

	auto csvLinkCounts = [dtc](const std::string&                           label,
	                           std::function<uint32_t(DTCLib::DTC_Link_ID)> readFn) {
		std::ostringstream line;
		line << label << ": ";
		for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		{
			if(i)
				line << ", ";
			line << readFn(DTCLib::DTC_ROC_Links[i]);
		}
		line << "\n";
		return line.str();
	};

	std::ostringstream performance;
	performance << "=== ROC Link Counters [Links 0-5] ===\n";
	performance << csvLinkCounts(
	    "    TX EWM Count         ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadTXEventWindowMarkerCount(l); });
	performance << csvLinkCounts(
	    "    TX Heartbeat Count   ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadTXHeartbeatPacketCount(l); });
	performance << csvLinkCounts(
	    "    TX Data Request Count",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadTXDataRequestPacketCount(l); });
	performance << csvLinkCounts(
	    "    TX Null HBP Count    ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadTXNullHeartbeatCount(l); });
	performance << csvLinkCounts(
	    "    TX Non-null HBP Count",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadTXNonnullHeartbeatCount(l); });
	performance << csvLinkCounts(
	    "    TX Blocked HBP Count ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadTXBlockedHeartbeatCount(l); });
	performance
	    << csvLinkCounts(  // since 2026-11-04 only STORED headers; received = this + wrong-tag dropped
	           "    Rx Data Header Count ",
	           [dtc](DTCLib::DTC_Link_ID l) {
		           return dtc->ReadRXDataHeaderPacketCount(l);
	           });
	performance << csvLinkCounts(
	    "    Rx Data Packet Count ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadRXDataPacketCount(l); });
	performance << csvLinkCounts(
	    "    Rx DH Timeout Count  ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadReceiveDHTimeoutCount(l); });
	// 2026-11-04 counters: Data Headers dropped for a wrong Event Window Tag, and Data Payload packets dropped
	// (with a wrong-tag header, or with no accepted header). 16-bit, cleared by SoftReset only.
	performance << csvLinkCounts(
	    "    Rx DH Wrong-Tag Drop ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadReceiveDroppedDHCount(l); });
	performance << csvLinkCounts(
	    "    Rx DP Dropped Count  ",
	    [dtc](DTCLib::DTC_Link_ID l) { return dtc->ReadReceiveDroppedDPCount(l); });

	// DEPRECATED: 0x914C DH-to-ROCDone timeout flag no longer implemented in hardware
	// {
	// 	uint32_t dhToFlags = dtc->ReadROCReplyTimeoutErrorRegister();
	// 	performance << "    DH-to-ROCDone TO Flag: 0x" << std::hex << dhToFlags << std::dec << "\n";
	// }
	{
		auto bin8 = [](uint8_t v) {
			std::string s(9, '0');
			s[4] = '_';
			for(int i = 7; i >= 0; --i)
			{
				int pos = (7 - i) + ((7 - i) >= 4 ? 1 : 0);
				s[pos]  = (v & (1 << i)) ? '1' : '0';
			}
			return s;
		};
		uint32_t linkEn = dtc->ReadLinkEnabledData();
		performance << "    Link Enable          : Tx " << bin8(linkEn & 0xFF) << "  Rx "
		            << bin8((linkEn >> 8) & 0xFF) << "\n";
	}

	__SET_ARG_OUT__("Protocol Counters", protocol.str());
	__SET_ARG_OUT__("Performance Counters", performance.str());
}  // end DTCCounters()

//========================================================================
void DTCFrontEndInterface::readRxDiagFIFO(__ARGS__)
{
	DTCLib::DTC_Link_ID LinkIndex =
	    DTCLib::DTC_Link_ID(__GET_ARG_IN__("LinkIndex", uint8_t));

	__SET_ARG_OUT__("Diagnostic RX FIFO",
	                getDTC()->FormatRXDiagFifo(DTCLib::DTC_ROC_Links[LinkIndex]));

}  //end readRxDiagFIFO()

//========================================================================
void DTCFrontEndInterface::readTxDiagFIFO(__ARGS__)
{
	DTCLib::DTC_Link_ID LinkIndex =
	    DTCLib::DTC_Link_ID(__GET_ARG_IN__("LinkIndex", uint8_t));

	__SET_ARG_OUT__("Diagnostic TX FIFO",
	                getDTC()->FormatTXDiagFifo(DTCLib::DTC_ROC_Links[LinkIndex]));

}  //end readTxDiagFIFO()

//========================================================================
void DTCFrontEndInterface::GetDTCErrors(__ARGS__)
{
	// Same register set DTCLib logs on its own when an extraction function hits corrupt data.
	__SET_ARG_OUT__("DTC Errors", "\n" + getDTC()->ReadDTCErrors());
}  // end GetDTCErrors()

//========================================================================
void DTCFrontEndInterface::GetRTFInterfaceStatus(__ARGS__)
{
	std::ostringstream outss;

	outss << getCFORTFSettingsStatusAndErrors();

	uint32_t rtfHist   = getDTC()->ReadRTFHistIdelay();
	uint32_t idelayTap = (rtfHist >> 27) & 0x1F;
	bool     idelayRdy = (rtfHist >> 26) & 1;
	bool     saturated = (rtfHist >> 10) & 1;
	uint32_t satBin    = (rtfHist >> 7) & 0x7;

	outss << "\n=== RTF Histogram & IDELAY ==="
	      << "\n";
	outss << "  IDELAY Tap: " << idelayTap << "  Ready: " << (idelayRdy ? "YES" : "NO")
	      << "  Saturated: "
	      << (saturated ? "YES (bin " + std::to_string(satBin) + ")" : "NO") << "\n";
	outss << "  Bins [0-4]: ";
	for(int bin = 0; bin < 5; ++bin)
	{
		if(bin)
			outss << ", ";
		outss << ((rtfHist >> (11 + bin * 3)) & 0x7);
	}
	outss << "\n";

	__SET_ARG_OUT__("RTF Interface Status", "\n" + outss.str());
}  //end GetRTFInterfaceStatus()

//========================================================================
void DTCFrontEndInterface::RTFMarkerOffsetApply(__ARGS__)
{
	auto     dtc       = getDTC();
	uint32_t rtfHist   = dtc->ReadRTFHistIdelay();
	bool     saturated = (rtfHist >> 10) & 1;
	uint32_t satBin    = (rtfHist >> 7) & 0x7;

	if(!saturated || satBin == 7)
	{
		__SS__ << "RTF histogram has not saturated (saturated=" << saturated
		       << ", bin=" << satBin << "); cannot apply offset.";
		__SS_THROW__;
	}

	int impliedPos = 2 - static_cast<int>(satBin);

	uint32_t cfoErr      = dtc->ReadCFOLinkErrorRegister();
	int      measuredPos = dtc->ReadCFOMeasuredMarkerPosition(cfoErr);

	dtc->SetCFOSamplePermanentOffset(impliedPos);
	int readback = dtc->ReadCFOSamplePermanentOffset();

	std::ostringstream outss;
	outss << "RTF Hist Sat Bin: " << satBin << " ==> " << impliedPos
	      << "  (CFO Marker Pos: " << measuredPos << ")"
	      << ";  Permanent Offset set to " << impliedPos << " (readback " << readback
	      << ").";

	__FE_COUT_INFO__ << outss.str() << __E__;
	__SET_ARG_OUT__("RTF Marker Offset Result", outss.str());
}  //end RTFMarkerOffsetApply()

//========================================================================
void DTCFrontEndInterface::FixCFOClockEdge(__ARGS__)
{
	auto dtc = getDTC();

	// wait for CFO TX Clock Markers > 1000 before checking errors
	{
		uint32_t markers     = dtc->ReadCFOTXClockMarkerCountLink6();
		uint32_t prevMarkers = markers;
		int      polls       = 0;
		while(markers <= 1000)
		{
			usleep(100000);
			markers = dtc->ReadCFOTXClockMarkerCountLink6();
			++polls;
			if(markers == prevMarkers && polls >= 5)
			{
				__FE_SS__ << "Fix CFO Clock Edge: no CFO clock markers arriving on DTC "
				          << getInterfaceUID() << " (count stuck at " << markers
				          << " after " << (polls * 100) << " ms).";
				__FE_SS_THROW__;
			}
			if(polls >= 30)
			{
				__FE_SS__ << "Fix CFO Clock Edge: CFO clock markers too slow on DTC "
				          << getInterfaceUID() << " (" << markers
				          << " after 3 s, need > 1000).";
				__FE_SS_THROW__;
			}
			prevMarkers = markers;
		}
	}

	uint32_t cfoErr = dtc->ReadCFOLinkErrorRegister();

	bool txMarkers = dtc->ReadCFOEventStartMarkerTxError(cfoErr) ||
	                 dtc->ReadCFOClockMarkerTxError(cfoErr);
	bool rxToTx    = dtc->ReadCFORxToTxDataCorruptionError(cfoErr);

	uint32_t cdcDiag        = dtc->ReadCFOCDCDiag();
	uint32_t parityMismatch = (cdcDiag >> 16) & 0xFFFF;
	uint32_t batchSlip      = cdcDiag & 0xFFFF;

	bool needsFlip = txMarkers || rxToTx || parityMismatch || batchSlip;

	std::ostringstream outss;
	if(needsFlip)
	{
		int newEdge = dtc->ToggleExternalCFOSampleEdge();
		usleep(100000);  // let the RTF clock histogram saturate
		dtc->SoftReset();
		outss << "CFO interface errors present ("
		      << "TxMarkers=" << (txMarkers ? "x" : " ")
		      << " Rx-to-Tx=" << (rxToTx ? "x" : " ") << " Parity=" << parityMismatch
		      << " BatchSlip=" << batchSlip << "); toggled CFO clock edge to "
		      << (newEdge ? "negedge (falling)" : "posedge (rising)")
		      << " and issued a DTC Soft Reset.";
	}
	else
	{
		outss << "No edge-related errors present; CFO clock edge left unchanged.";
	}

	__FE_COUT_INFO__ << outss.str() << __E__;
	__SET_ARG_OUT__("Fix CFO Clock Edge Result", outss.str());
}  //end FixCFOClockEdge()

//========================================================================
void DTCFrontEndInterface::EVBHighLevelCounters(__ARGS__)
{
	auto dtc = getDTC();

	uint32_t reg9200 = dtc->ReadEVBHighLevelCounters0();
	uint32_t reg9204 = dtc->ReadEVBHighLevelCounters1();
	uint32_t reg9208 = dtc->ReadEVBHighLevelCounters2();
	uint32_t reg920C = dtc->ReadEVBHighLevelCounters3();

	std::ostringstream o;
	o << "=== EVB High Level Counters ===\n";
	o << "  0x9200:  ROC input words:              " << dtc->ReadEVBROCInputWords(reg9200)
	  << "\n";
	o << "           Self-transfer words:          "
	  << dtc->ReadEVBSelfTransferWords(reg9200) << "\n";
	o << "  0x9204:  DDR FIFO write words:         "
	  << dtc->ReadEVBDDRFIFOWriteWords(reg9204) << "\n";
	o << "           DDR->TX words:                " << dtc->ReadEVBDDRToTXWords(reg9204)
	  << "\n";
	o << "  0x9208:  Buffer manager output words:  "
	  << dtc->ReadEVBBufferManagerOutputWords(reg9208) << "\n";
	o << "           DMA output words:             "
	  << dtc->ReadEVBDMAOutputWords(reg9208) << "\n";
	o << "  0x920C:  GBE RX words:                 " << dtc->ReadEVBGBERXWords(reg920C)
	  << "\n";

	__SET_ARG_OUT__("EVB High Level Counters", "\n" + o.str());
}  //end EVBHighLevelCounters()

// //========================================================================
// void DTCFrontEndInterface::ROCDestroy(__ARGS__)
// {

//	rocs_.clear();

// } //end ROCDestroy()
// //========================================================================
// void DTCFrontEndInterface::ROCInstantiate(__ARGS__)
// {
//	createROCs();

// } //end ROCInstantiate()

//========================================================================
void DTCFrontEndInterface::DTCInstantiate(__ARGS__) { DTCInstantiate(); }

//========================================================================
void DTCFrontEndInterface::DTCInstantiate()
{
	if(thisDTC_)
		delete thisDTC_;
	thisDTC_ = nullptr;

	DTCLib::DTC_SimMode mode =
	    emulate_cfo_ ? DTCLib::DTC_SimMode_NoCFO : DTCLib::DTC_SimMode_Disabled;
	if(emulatorMode_)
		mode = DTCLib::
		    DTC_SimMode_Performance;  //This is simple ROC emulator style simulation

	unsigned dtc_class_roc_mask = 0;
	// create roc mask for DTC
	auto rocLink = Configurable::getSelfNode().getNode("LinkToROCGroupTable");
	if(!rocLink.isDisconnected())
	{
		std::vector<std::pair<std::string, ConfigurationTree>> rocChildren =
		    rocLink.getChildren();

		__FE_COUTV__(rocChildren.size());
		roc_mask_          = 0;
		roc_emulated_mask_ = 0;

		for(auto& roc : rocChildren)
		{
			bool enabled  = roc.second.getNode("Status").getValue<bool>();
			bool emulated = roc.second.getNode("EmulateInDTCHardware").getValue<bool>();

			__FE_COUT__ << "roc uid " << roc.first << (enabled ? " enabled" : "")
			            << (emulated ? " emulated" : "") << __E__;

			if(enabled)
			{
				int linkID = roc.second.getNode("linkID").getValue<int>();
				roc_mask_ |= (0x1 << linkID);
				if(emulated)
					roc_emulated_mask_ |= (0x1 << linkID);
				dtc_class_roc_mask |=
				    (0x1 << (linkID * 4));  // the DTC class instantiation expects each
				                            // ROC has its own hex nibble
			}
		}

		__FE_COUT__ << "DTC roc_mask_ = 0x" << std::hex << roc_mask_ << std::dec << __E__;
		__FE_COUT__ << "roc_mask to instantiate DTC class = 0x" << std::hex
		            << dtc_class_roc_mask << std::dec << __E__;

		has_real_roc_flow_    = false;
		real_roc_flow_reason_ = "";

		// EnableROCConfigureStep explicitly false forces the no-ROC path only when an
		// active CFO is in this subsystem (the CFO subsystem's instance of a DTC does not
		// own the ROC links). In a subsystem without an active CFO (detector subsystem)
		// the override is not applied and the ROC rules below decide.
		bool enableROCConfigureStep = true;  // default: allow other rules to decide
		try
		{
			enableROCConfigureStep = Configurable::getSelfNode()
			                             .getNode("EnableROCConfigureStep")
			                             .getValue<bool>();
		}
		catch(...)
		{
		}

		const bool activeCFOInSubsystem = subsystemHasCFO();
		__FE_COUTV__(enableROCConfigureStep);
		__FE_COUTV__(activeCFOInSubsystem);

		if(!enableROCConfigureStep && activeCFOInSubsystem)
		{
			// Explicit opt-out in the CFO subsystem — skip real-ROC classification entirely
			has_real_roc_flow_ = false;
			real_roc_flow_reason_ =
			    "EnableROCConfigureStep=false and active CFO in this subsystem";
		}
		else
		{
			if((roc_mask_ & ~roc_emulated_mask_) != 0)
			{
				has_real_roc_flow_    = true;
				real_roc_flow_reason_ = "non-emulated ROC present";
			}

			if(!has_real_roc_flow_)
			{
				for(auto& roc : rocChildren)
				{
					if(!roc.second.getNode("Status").getValue<bool>())
						continue;
					try
					{
						if(!roc.second.getNode("ROCTypeLinkTable").isDisconnected())
						{
							has_real_roc_flow_ = true;
							real_roc_flow_reason_ =
							    "ROC '" + roc.first + "' has ROCTypeLinkTable";
							break;
						}
					}
					catch(...)
					{
					}
					try
					{
						if(!roc.second.getNode("LinkToSlowControlsChannelTable")
						        .isDisconnected())
						{
							has_real_roc_flow_ = true;
							real_roc_flow_reason_ =
							    "ROC '" + roc.first +
							    "' has LinkToSlowControlsChannelTable";
							break;
						}
					}
					catch(...)
					{
					}
				}
			}

			if(!has_real_roc_flow_)
			{
				if(enableROCConfigureStep)
				{
					// EnableROCConfigureStep is true — use it as final rule
					has_real_roc_flow_    = true;
					real_roc_flow_reason_ = "EnableROCConfigureStep is true";
				}
				else
					real_roc_flow_reason_ =
					    "EnableROCConfigureStep=false and all ROCs emulated or none";
			}
		}

	}  // end create roc mask

	__FE_COUT__ << "Real ROC flow: " << (has_real_roc_flow_ ? "YES" : "NO") << " ("
	            << real_roc_flow_reason_ << ")" << __E__;

	// DTC firmware design version must match ReadDesignDate()_ReadVivadoVersion() [ ignoring ReadDesignVersionNumber() for now ]
	// for example the string might be "Jun/13/2023 16:00	raw-data: 0x23061316" + "_22.1"
	std::string expectedDesignVersion = "";
	try
	{
		expectedDesignVersion =
		    getSelfNode().getNode("ExpectedFirmwareVersion").getValueWithDefault("");
	}
	catch(const std::runtime_error& e)
	{
		//ignoring missing field, so not enforcing firmware version
	}

	__FE_COUT__ << "DTC arguments..." << std::endl;
	__FE_COUTV__(mode);
	__FE_COUTV__(deviceIndex_);
	__FE_COUTV__(dtc_class_roc_mask);
	__FE_COUTV__(expectedDesignVersion);
	__FE_COUTV__(skipInit_);
	__FE_COUT__ << "END DTC arguments..." << std::endl;

	size_t dtcPos = getInterfaceUID().find("DTC");
	if(dtcPos != std::string::npos && dtcPos + 3 < getInterfaceUID().size())
	{
		__FE_COUT__ << "Checking that PCIe device matches guidance in UID '"
		            << getInterfaceUID() << "'..." << __E__;

		bool mismatch = false;
		if(getInterfaceUID()[dtcPos + 3] == '_' || getInterfaceUID()[dtcPos + 3] == '-')
		{
			__FE_COUTT__ << "Checking that PCIe device matches guidance in UID with _/- '"
			             << getInterfaceUID() << "'..." << __E__;
			if(dtcPos + 4 < getInterfaceUID().size() &&
			   uint8_t(getInterfaceUID()[dtcPos + 4]) - 48 !=
			       uint8_t(
			           deviceIndex_))  //convert ascii '0' '1' .. to number deviceIndex_
				mismatch = true;
		}
		else if(uint8_t(getInterfaceUID()[dtcPos + 3]) - 48 < 4 &&
		        uint8_t(getInterfaceUID()[dtcPos + 3]) - 48 !=
		            uint8_t(
		                deviceIndex_))  //convert ascii '0' '1' .. to number deviceIndex_
			mismatch = true;

		if(mismatch)
		{
			__FE_SS__
			    << "PCIe device index '" << deviceIndex_
			    << "' does not match guidance in UID '" << getInterfaceUID()
			    << "' - would expect 'DTC" << deviceIndex_
			    << "' in the UID string for this device. Please use DTC<device index> in "
			       "your naming convention, or remove the 'DTC' keyword from the UID."
			    << __E__;
			__FE_COUT_WARN__ << ss.str();
		}
	}

	// instantiate DTC with the appropriate ROCs enabled
	thisDTC_ = new DTCLib::DTC(
	    mode,
	    deviceIndex_,
	    dtc_class_roc_mask,
	    expectedDesignVersion,
	    mode != DTCLib::DTC_SimMode_Performance /* skipInit */
	    ,  //always skip init for real hardware, and use ots configure setup; allow init for simulation
	    "" /* simMemoryFile */,
	    getInterfaceUID());

	try  //attempt to print out firmware version to the log
	{
		std::string designVersion = getDTC()->ReadDesignVersion();
		__FE_COUTV__(designVersion);
	}
	catch(...)
	{
	}  //hide exception to finish instantiation (likely exception is from a need to reset PCIe)
	__FE_COUT__ << "Linux Kernel Driver Version: " << getDevice()->get_driver_version()
	            << __E__;

	createROCs();
	registerFEMacros();

	// DTC-specific info
	dtc_location_in_chain_ =
	    getSelfNode().getNode("LocationInChain").getValue<unsigned int>();

	__FE_COUT_INFO__ << "DTC instantiated with name: " << getInterfaceUID()
	                 << " dtc_location_in_chain_ = " << dtc_location_in_chain_
	                 << " talking to /dev/mu2e" << deviceIndex_ << __E__;

}  //end DTCInstantiate()

//========================================================================
void DTCFrontEndInterface::EnableDTCLink(__ARGS__)
{
	uint32_t linkIndexVal = __GET_ARG_IN__(
	    "Target Link or Mask (Default = -1 := all configured ROC links, or 0x11111111 := "
	    "all)",
	    uint32_t,
	    -1 /* all configured ROC links */);
	bool enableTx = __GET_ARG_IN__("Set Link Tx Enable (Default := false)", bool, false);
	bool enableRx = __GET_ARG_IN__("Set Link Rx Enable (Default := false)", bool, false);

	__FE_COUT__ << "linkIndexVal = 0x" << std::hex << linkIndexVal << std::dec << __E__;
	__FE_COUTV__(enableTx);
	__FE_COUTV__(enableRx);

	std::set<DTCLib::DTC_Link_ID> targetLinks;
	if(linkIndexVal == uint32_t(-1))
	{
		for(auto& roc : rocs_)
			targetLinks.insert(roc.second->getLinkID());
		if(targetLinks.empty())
		{
			__FE_SS__
			    << "Target -1 selects the links of configured ROCs, but this DTC has "
			       "no ROCs configured. Give an explicit link 0-7 or a mask."
			    << __E__;
			__FE_SS_THROW__;
		}
	}
	else if(linkIndexVal > 7)  //use link mask, one nibble per link
	{
		for(unsigned int link = 0; link < 8; ++link)
			if((1 << (link * 4)) & linkIndexVal)
				targetLinks.insert(DTCLib::DTC_Link_ID(link));
		if(targetLinks.empty())
		{
			__FE_SS__ << "Target Link Mask 0x" << std::hex << linkIndexVal
			          << " selects no link (use bits 0, 4, 8, ... 28 for links 0-7)!"
			          << __E__;
			__FE_SS_THROW__;
		}
	}
	else  //use link index
		targetLinks.insert(DTCLib::DTC_Link_ID(linkIndexVal));

	for(auto link : targetLinks)
	{
		__FE_COUT__ << "Setting link " << link << " Tx=" << enableTx << " Rx=" << enableRx
		            << __E__;
		getDTC()->EnableLink(link, DTCLib::DTC_LinkEnableMode(enableTx, enableRx));
	}

	__SET_ARG_OUT__("Result", getDTC()->FormatLinkEnable());
}  //end EnableDTCLink()

//========================================================================
void DTCFrontEndInterface::ResetDTCLinks(__ARGS__)
{
	getDTC()->ResetSERDESTX(DTCLib::DTC_Link_ID::DTC_Link_ALL);
	getDTC()->ResetSERDESRX(DTCLib::DTC_Link_ID::DTC_Link_ALL);
	getDTC()->ResetSERDES(DTCLib::DTC_Link_ID::DTC_Link_ALL);
}  //end ResetDTCLinks()

//========================================================================
void DTCFrontEndInterface::ConfigureForTimingChain(__ARGS__)
{
	int stepIndex = __GET_ARG_IN__("StepIndex", int);

	const int numSubSteps = 2;  // 0: reset+disable, 1: JA setup

	if(stepIndex == -1)
	{
		for(int i = 0; i < numSubSteps; ++i)
		{
			configureForTimingChain(i);
			usleep(1000);
		}
	}
	else
		configureForTimingChain(stepIndex);

}  //end ConfigureForTimingChain()

//========================================================================
void DTCFrontEndInterface::SoftReset(__ARGS__)
{
	CFOandDTCCoreVInterface::SoftReset(feMacroStruct, argsIn, argsOut);

	getDTC()->ClearRXCDRUnlockCount(DTCLib::DTC_Link_CFO);
	getDTC()->ClearJitterAttenuatorUnlockCount();
	getDTC()->ClearJitterAttenuatorRecoveredClockLOSCount();
	getDTC()->ClearJitterAttenuatorExternalClockLOSCount();
}  //end SoftReset()

//========================================================================
void DTCFrontEndInterface::ResetCFOLinkRx(__ARGS__)
{ getDTC()->ResetSERDESRX(DTCLib::DTC_Link_ID::DTC_Link_CFO); }  //end ResetCFOLinkRx()
//========================================================================
void DTCFrontEndInterface::ResetCFOLinkTx(__ARGS__)
{
	getDTC()->ResetSERDESTX(DTCLib::DTC_Link_ID::DTC_Link_CFO);
}  //end ReseResetCFOLinkTxtCFORx()
//========================================================================
void DTCFrontEndInterface::ResetCFOLinkRxPLL(__ARGS__)
{
	getDTC()->ResetSERDESPLL(DTCLib::DTC_PLL_ID::DTC_PLL_CFO_RX);
}  //end ResetCFOLinkRxPLL()
//========================================================================
void DTCFrontEndInterface::ResetCFOLinkTxPLL(__ARGS__)
{
	getDTC()->ResetSERDESPLL(DTCLib::DTC_PLL_ID::DTC_PLL_CFO_TX);
}  //end ResetCFOLinkTxPLL()

//========================================================================
void DTCFrontEndInterface::GetDTCIdAndEVBInfo(__ARGS__)
{
	__SET_ARG_OUT__("Result",
	                getDTC()->FormatEVBLocalParitionIDMACIndex() + std::string("\n") +
	                    getDTC()->FormatEVBClusterInfo());
}  //end GetDTCIdAndEVBInfo()

//========================================================================
void DTCFrontEndInterface::SetDTCIdAndEVBInfo(__ARGS__)
{
	uint8_t DTCid        = __GET_ARG_IN__("DTC ID", uint8_t);
	uint8_t evbMode      = __GET_ARG_IN__("EVB Mode", uint8_t);
	uint8_t evbPartition = __GET_ARG_IN__("EVB Partition ID", uint8_t);
	uint8_t evbMAC       = __GET_ARG_IN__("EVB Self MAC Address Last Byte", uint8_t);

	__FE_COUTV__((int)DTCid);
	__FE_COUTV__((int)evbMode);
	__FE_COUTV__((int)evbPartition);
	__FE_COUTV__((int)evbMAC);

	getDTC()->SetEVBInfo(DTCid, evbMode, evbPartition, evbMAC);

	uint16_t deadTime       = __GET_ARG_IN__("EVB Dead Time in Cluster", uint16_t);
	uint8_t  NumOfDTCs      = __GET_ARG_IN__("EVB Number of DTCs in Cluster", uint8_t, 1);
	uint8_t  evbBaseAddress = __GET_ARG_IN__("EVB Cluster Base DTC MAC Address", uint8_t);

	__FE_COUTV__(deadTime);
	__FE_COUTV__((int)NumOfDTCs);
	if(NumOfDTCs == 0)
	{
		__FE_SS__ << "Invalid input for Number of DTCs in Cluster: " << (int)NumOfDTCs
		          << ". This value must be at least 1." << __E__;
		__FE_SS_THROW__;
	}
	__FE_COUTV__((int)evbBaseAddress);
	getDTC()->SetEVBClusterInfo(deadTime, evbBaseAddress, NumOfDTCs);

	getDTC()
	    ->SoftReset();  //to invalidate destination address cycles, now need the first Event Window Marker to synchronize

	__SET_ARG_OUT__("Result",
	                getDTC()->FormatEVBLocalParitionIDMACIndex() + std::string("\n") +
	                    getDTC()->FormatEVBClusterInfo());
}  //end SetDTCIdAndEVBInfo()

//========================================================================
static uint32_t hostnameToEVBAddress(const std::string& shortHostname)
{
	uint32_t subsystemOffset = 0;
	if(shortHostname.find("calo") != std::string::npos)
		subsystemOffset = 100;
	else if(shortHostname.find("extmon") != std::string::npos)
		subsystemOffset = 230;
	else if(shortHostname.find("crv") != std::string::npos)
		subsystemOffset = 200;
	else if(shortHostname.find("stm") != std::string::npos)
		subsystemOffset = 220;

	std::vector<std::string> parts;
	StringMacros::getVectorFromString(shortHostname, parts, {'-'});
	return subsystemOffset + atoi(parts.back().c_str()) * 2;
}  //end hostnameToEVBAddress()

//========================================================================
// Splits a node name (e.g. trk-09, mu2e-trk-09) or a DTC name (e.g. trk-09-DTC0) into
// subsystem name, node number and DTC index. dtcIndex is -1 when the name is a whole node.
// Case is ignored, and '-', '_' and spaces are ignored, so Trk09_DTC0, TRK09DTC0 and
// trk-09-dtc0 are the same DTC.
static void parseEVBNodeName(const std::string& nodeName,
                             std::string&       subsystemName,
                             int&               nodeNumber,
                             int&               dtcIndex)
{
	// lower case, without separators
	std::string normalizedName;
	for(const char nameCharacter : nodeName)
	{
		if(nameCharacter == '-' || nameCharacter == '_' ||
		   isspace((unsigned char)nameCharacter))
			continue;
		normalizedName += (char)tolower((unsigned char)nameCharacter);
	}

	// drop the optional "mu2e" hostname prefix
	if(normalizedName.compare(0, 4, "mu2e") == 0)
		normalizedName = normalizedName.substr(4);

	// optional trailing "dtc<index>"
	dtcIndex                 = -1;
	const size_t dtcPosition = normalizedName.rfind("dtc");
	bool         nameIsValid = true;
	if(dtcPosition != std::string::npos && dtcPosition + 3 < normalizedName.size())
	{
		const std::string dtcIndexText = normalizedName.substr(dtcPosition + 3);
		if(dtcIndexText.find_first_not_of("0123456789") == std::string::npos)
		{
			dtcIndex       = atoi(dtcIndexText.c_str());
			normalizedName = normalizedName.substr(0, dtcPosition);
		}
	}

	// then <subsystem letters><node number digits>
	const size_t nodeNumberPosition = normalizedName.find_first_of("0123456789");
	if(nodeNumberPosition == std::string::npos || nodeNumberPosition == 0 ||
	   normalizedName.find_first_not_of("0123456789", nodeNumberPosition) !=
	       std::string::npos)
		nameIsValid = false;

	if(!nameIsValid || (dtcIndex != -1 && dtcIndex != 0 && dtcIndex != 1))
	{
		__SS__ << "Invalid EVB node name '" << nodeName
		       << "'. Expected a node like 'trk-09' or one DTC like 'trk-09-DTC0' "
		          "(case, '-' and '_' are ignored, so 'Trk09_DTC0' is also accepted)."
		       << __E__;
		__SS_THROW__;
	}

	nodeNumber    = atoi(normalizedName.substr(nodeNumberPosition).c_str());
	subsystemName = normalizedName.substr(0, nodeNumberPosition);
}  //end parseEVBNodeName()

//========================================================================
// Counts the skipped DTC addresses that are below the given DTC of the given node and in
// the same subsystem. A whole node in the list counts 2, one DTC counts 1. The count is
// subtracted from the address so that the DTCs present get consecutive addresses.
static uint32_t countEVBSkippedAddressesBelow(const std::string& shortHostname,
                                              int                deviceIndex,
                                              const std::string& skippedNodeList)
{
	std::string targetSubsystemName;
	int         targetNodeNumber, targetDtcIndex;
	parseEVBNodeName(
	    shortHostname, targetSubsystemName, targetNodeNumber, targetDtcIndex);
	const int targetPosition = targetNodeNumber * 2 + deviceIndex;

	std::vector<std::string> skippedNodes;
	StringMacros::getVectorFromString(skippedNodeList, skippedNodes, {','});

	uint32_t skippedCount = 0;
	for(const auto& skippedNode : skippedNodes)
	{
		if(skippedNode.empty())
			continue;

		std::string skippedSubsystemName;
		int         skippedNodeNumber, skippedDtcIndex;
		parseEVBNodeName(
		    skippedNode, skippedSubsystemName, skippedNodeNumber, skippedDtcIndex);
		if(skippedSubsystemName != targetSubsystemName)
			continue;

		for(int dtcIndex = 0; dtcIndex < 2; ++dtcIndex)
		{
			if(skippedDtcIndex != -1 && skippedDtcIndex != dtcIndex)
				continue;

			const int skippedPosition = skippedNodeNumber * 2 + dtcIndex;
			if(skippedPosition == targetPosition)
			{
				__SS__ << "DTC" << deviceIndex << " of '" << shortHostname
				       << "' is in the EVB skipped node list '" << skippedNodeList
				       << "', so it has no EVB address." << __E__;
				__SS_THROW__;
			}
			if(skippedPosition < targetPosition)
				++skippedCount;
		}
	}
	return skippedCount;
}  //end countEVBSkippedAddressesBelow()

//========================================================================
// Returns true when the given DTC of the given node is named in the skipped list, either
// as its whole node or as that one DTC.
static bool isDTCInEVBSkippedNodeList(const std::string& shortHostname,
                                      int                deviceIndex,
                                      const std::string& skippedNodeList)
{
	std::string targetSubsystemName;
	int         targetNodeNumber, targetDtcIndex;
	parseEVBNodeName(
	    shortHostname, targetSubsystemName, targetNodeNumber, targetDtcIndex);

	std::vector<std::string> skippedNodes;
	StringMacros::getVectorFromString(skippedNodeList, skippedNodes, {','});

	for(const auto& skippedNode : skippedNodes)
	{
		if(skippedNode.empty())
			continue;

		std::string skippedSubsystemName;
		int         skippedNodeNumber, skippedDtcIndex;
		parseEVBNodeName(
		    skippedNode, skippedSubsystemName, skippedNodeNumber, skippedDtcIndex);
		if(skippedSubsystemName == targetSubsystemName &&
		   skippedNodeNumber == targetNodeNumber &&
		   (skippedDtcIndex == -1 || skippedDtcIndex == deviceIndex))
			return true;
	}
	return false;
}  //end isDTCInEVBSkippedNodeList()

//========================================================================
void DTCFrontEndInterface::EVBInit(__ARGS__)
{
	auto dtc = getDTC();

	std::string              hostname = __ENV__("HOSTNAME");
	std::vector<std::string> hostSplit;
	StringMacros::getVectorFromString(hostname, hostSplit, {'.'});
	std::string shortHostname = hostSplit[0];

	std::string skippedNodeList = __GET_ARG_IN__(
	    "EVB Skipped Nodes as CSV of hostnames or DTCs (e.g. trk-09, trk-10-DTC0) "
	    "(Default := none)",
	    std::string,
	    "");

	// A DTC in the skipped list is not part of event building: it gets no address, its EVB
	// link is turned off (Tx and Rx), and nothing else on it is touched (no Soft Reset).
	if(isDTCInEVBSkippedNodeList(shortHostname, deviceIndex_, skippedNodeList))
	{
		dtc->DisableLink(DTCLib::DTC_Link_EVB);
		auto skippedEVBLinkEnabled =
		    dtc->ReadLinkEnabled(DTCLib::DTC_Link_ID::DTC_Link_EVB);

		std::ostringstream skippedSs;
		skippedSs << "\nDTC" << deviceIndex_ << " of '" << shortHostname
		          << "' is in the EVB skipped node list '" << skippedNodeList
		          << "': it gets no EVB address and its EVB link was disabled. No Soft "
		             "Reset was sent."
		          << "\nEVB Link:          "
		          << (skippedEVBLinkEnabled.TransmitEnable ? "Tx ON" : "Tx OFF")
		          << "     " << (skippedEVBLinkEnabled.ReceiveEnable ? "Rx ON" : "Rx OFF")
		          << "\n";
		__FE_COUT__ << skippedSs.str() << __E__;
		__SET_ARG_OUT__("Result", skippedSs.str());
		return;
	}

	uint32_t skippedAddressCount =
	    countEVBSkippedAddressesBelow(shortHostname, deviceIndex_, skippedNodeList);

	__FE_COUTV__(skippedNodeList);
	__FE_COUTV__(skippedAddressCount);

	uint32_t macAddress =
	    hostnameToEVBAddress(shortHostname) + deviceIndex_ - skippedAddressCount;

	int partitionInput = __GET_ARG_IN__("EVB Partition ID (Default := 0x99)", int, 0x99);
	if(partitionInput < 0 || partitionInput > 0xFF)
	{
		__FE_SS__ << "Invalid EVB Partition ID: " << partitionInput
		          << ". Must be 0-255 (0x00-0xFF)." << __E__;
		__FE_SS_THROW__;
	}

	uint8_t  DTCid        = macAddress;
	uint8_t  evbMode      = 0;
	uint8_t  evbPartition = static_cast<uint8_t>(partitionInput);
	uint8_t  evbMAC       = macAddress;
	uint16_t deadTime     = 0x0020;

	__FE_COUTV__(hostname);
	__FE_COUTV__(macAddress);
	__FE_COUTV__((int)DTCid);

	uint8_t NumOfDTCs =
	    __GET_ARG_IN__("EVB Number of DTCs in Cluster (Default := 1)", uint8_t, 1);

	std::string baseDTCHostname = __GET_ARG_IN__(
	    "EVB Cluster Base DTC Address as hostname (e.g. calo-01, trk-04) (Default := "
	    "auto)",
	    std::string,
	    shortHostname);
	uint8_t evbBaseAddr = hostnameToEVBAddress(baseDTCHostname) -
	                      countEVBSkippedAddressesBelow(
	                          baseDTCHostname, 0 /*deviceIndex*/, skippedNodeList);

	__FE_COUTV__(baseDTCHostname);
	__FE_COUTV__((int)evbBaseAddr);

	if(evbBaseAddr > evbMAC)
	{
		__FE_SS__ << "EVB Cluster Base DTC Address (StartNode) 0x" << std::hex
		          << (int)evbBaseAddr << " from hostname '" << baseDTCHostname
		          << "' is greater than this DTC's Local MAC 0x" << (int)evbMAC
		          << " from hostname '" << shortHostname << "' + device index "
		          << std::dec << deviceIndex_
		          << ". The start node must be at or below every member of the cluster;"
		          << " check the base hostname argument." << __E__;
		__FE_SS_THROW__;
	}

	if(NumOfDTCs == 0)
	{
		__FE_SS__ << "Invalid input for Number of DTCs in Cluster: " << (int)NumOfDTCs
		          << ". This value must be at least 1." << __E__;
		__FE_SS_THROW__;
	}

	// 0x9118 bit 7 is a level; an earlier attempt or crash may have left it set, which keeps
	// link 7 dead.  SoftReset does clear it (bench 2026-09-24), but release it here anyway so
	// the state is known before the link is touched.
	dtc->SetEVBLinkSERDESReset(false);

	dtc->DisableLink(DTCLib::DTC_Link_EVB);
	dtc->SetEVBInfo(DTCid, evbMode, evbPartition, evbMAC);
	dtc->SetEVBClusterInfo(deadTime, evbBaseAddr, NumOfDTCs);

	int ipgInput = __GET_ARG_IN__(
	    "EVB Interpacket Gap in GbE TX clocks (Default := no change)", int, -1);
	int idleWordsInput = __GET_ARG_IN__(
	    "EVB Idle Packet Words (8-byte words, Default := no change)", int, -1);

	if(ipgInput >= 0 || idleWordsInput >= 0)
	{
		uint16_t idleWordCount = (idleWordsInput >= 0)
		                             ? static_cast<uint16_t>(idleWordsInput)
		                             : dtc->ReadEVBIdlePacketWordCount();
		uint8_t  ipg           = (ipgInput >= 0) ? static_cast<uint8_t>(ipgInput)
		                                         : dtc->ReadEVBInterpacketGap();
		dtc->SetEVBPacketControlInfo(
		    idleWordCount,
		    ipg,
		    0);  // [7:0] is no longer used; the marker delay is in 0x92B8
		__FE_COUT__ << "Set EVB Packet Control (0x915C): Idle Words = "
		            << (int)idleWordCount << " (8-byte words), IPG = " << (int)ipg
		            << " txGbE clks." << __E__;
	}

	int idleBurstInput =
	    __GET_ARG_IN__("EVB Idle Burst per Dest Window (Default := no change)", int, -1);
	if(idleBurstInput >= 0)
	{
		dtc->SetEVBIdleBurst(static_cast<uint16_t>(idleBurstInput));
		__FE_COUT__ << "Set EVB Idle Burst (0x9170) = " << idleBurstInput
		            << " per destination window." << __E__;
	}

	dtc->EnableLink(DTCLib::DTC_Link_EVB);
	dtc->SoftReset();

	// Link-7 lock recovery.  "CDR LOCKED" (0x9140 bit 7) is the EVB link's own check: block
	// lock plus 255 idle words from the peer.  Recovery resets ONLY link 7 via 0x9118 bit 7
	// (a level: set, verify it reached the transceiver, clear, wait for the transceiver,
	// then wait for lock).  ROC links (bits 6:0) and the CFO link are never touched.
	std::string           peerVisible;
	DTCFrontEndInterface* peerFE =
	    findPeerDTCFrontEnd(deviceIndex_ == 0 ? 1 : 0, peerVisible);
	DTCLib::DTC* peerDTC = (peerFE && peerFE->thisDTC_) ? peerFE->thisDTC_ : nullptr;

	std::ostringstream linkSs;
	auto               dumpAll = [&](const std::string& label) {
		linkSs << dumpEVBLink7Registers(dtc, label);
		if(peerDTC)
			linkSs << dumpEVBLink7Registers(peerDTC, label + ", peer");
	};
	auto link7Locked = [&](DTCLib::DTC* d) {
		return (d->ReadSERDESRXCDRLockStatusRaw() & kLink7Bit) != 0;
	};

	int              evbLinkResetAttempts        = 0;
	static const int MAX_EVB_LINK_RESET_ATTEMPTS = 3;
	const bool       lockedAtStart = pollUntil([&] { return link7Locked(dtc); }, 200);
	dumpAll(lockedAtStart ? "after SoftReset, locked" : "after SoftReset, NOT locked");

	bool stopReason = false;
	while(!link7Locked(dtc) && !stopReason &&
	      evbLinkResetAttempts < MAX_EVB_LINK_RESET_ATTEMPTS)
	{
		++evbLinkResetAttempts;
		const std::string tag = "attempt " + std::to_string(evbLinkResetAttempts) + "/" +
		                        std::to_string(MAX_EVB_LINK_RESET_ATTEMPTS);
		__FE_COUT__ << "EVB link 7 not locked; " << tag << "." << __E__;

		// Lock needs 255 idle words from the peer.  The peer's TX block idles whenever its
		// transceiver is up -- 0x9114 bit 7 only gates data frames -- so peer health is its
		// 0x9138 link-7 bits and 0x9128 bit 7 only.  A peer whose transceiver is down can
		// never be locked to; resetting here is pointless.
		if(peerDTC)
		{
			const uint32_t peerDone = peerDTC->ReadSERDESResetDoneRaw();
			const uint32_t peerPll  = peerDTC->ReadSERDESPLLLockedRaw();
			if(!evbLink7TransceiverReady(peerDone, peerPll))
			{
				linkSs
				    << "  " << tag << ": peer " << peerDTC->getDeviceUID()
				    << " link-7 transceiver is not up (0x9138=0x" << std::hex << peerDone
				    << ", 0x9128=0x" << peerPll << std::dec
				    << "), so it sends no idles; this DTC cannot lock until the peer's "
				       "link 7 is up. Not resetting.\n";
				stopReason = true;
				break;
			}
		}
		else
			linkSs << "  " << tag << ": peer DTC not visible in this FESupervisor ("
			       << (peerVisible.empty() ? "none" : peerVisible)
			       << "); cannot verify the peer's link 7 is up.\n";

		dumpAll(tag + " before");

		// run stopped: TX off on this DTC is the safe sign
		dtc->DisableLink(DTCLib::DTC_Link_EVB);

		dtc->SetEVBLinkSERDESReset(true);
		const uint32_t heldDone = dtc->ReadSERDESResetDoneRaw();
		const uint32_t heldPll  = dtc->ReadSERDESPLLLockedRaw();
		const bool reached = (heldDone & kLink7ResetDoneMask) != kLink7ResetDoneMask ||
		                     !(heldPll & kLink7Bit);
		linkSs << "  " << tag << ": with 0x9118 bit 7 held: 0x9138=0x" << std::hex
		       << std::setw(8) << std::setfill('0') << heldDone << " 0x9128=0x"
		       << std::setw(8) << heldPll << std::dec << std::setfill(' ') << " -> "
		       << (reached ? "reset reached the transceiver"
		                   : "link-7 bits did not drop: this build's bit 7 does nothing "
		                     "(expected up to 0xd6092493)")
		       << "\n";
		dtc->SetEVBLinkSERDESReset(
		    false);  // release the level (SoftReset would also clear it)

		const bool xcvrReady = pollUntil(
		    [&] {
			    return evbLink7TransceiverReady(dtc->ReadSERDESResetDoneRaw(),
			                                    dtc->ReadSERDESPLLLockedRaw());
		    },
		    20);
		if(!xcvrReady)
		{
			linkSs << "  " << tag
			       << ": link-7 transceiver did not come back within 20 ms "
			          "(0x9138 bits 7/15/23/31 and 0x9128 bit 7): clocking fault, not a "
			          "lock fault. Stopping.\n";
			dtc->EnableLink(DTCLib::DTC_Link_EVB);
			stopReason = true;
			break;
		}

		dtc->EnableLink(DTCLib::DTC_Link_EVB);
		dtc->SoftReset();

		const bool locked = pollUntil([&] { return link7Locked(dtc); }, 200);
		linkSs << "  " << tag << ": this DTC " << (locked ? "LOCKED" : "not locked")
		       << " within 200 ms after release.\n";
		if(peerDTC)
		{
			// our reset stopped our TX, so the peer's lock dropped; it must return on its own
			const bool peerLocked = pollUntil([&] { return link7Locked(peerDTC); }, 200);
			linkSs << "  " << tag << ": peer " << peerDTC->getDeviceUID()
			       << (peerLocked ? " re-locked" : " did NOT re-lock")
			       << " within 200 ms.\n";
		}
		dumpAll(tag + " after");
	}

	{
		uint32_t val;
		for(int i = 0; i < 1000; ++i)
		{
			usleep(1000);
			val = dtc->ReadEVBStats(DTCLib::DTC_EVBStatsType_TxIdleCount, 0);
			if(val == 0)
				break;
		}
		if(val != 0)
		{
			__FE_SS__ << "EVB Stats BRAM did not clear after SoftReset. "
			          << "TxIdleCount = 0x" << std::hex << val << ". Expected 0."
			          << __E__;
			__FE_SS_THROW__;
		}
	}

	std::ostringstream macSs;
	auto evbLinkEn  = dtc->ReadLinkEnabled(DTCLib::DTC_Link_ID::DTC_Link_EVB);
	bool evbCDRLock = dtc->ReadSERDESRXCDRLock(DTCLib::DTC_Link_ID::DTC_Link_EVB);

	macSs << "\nExpected DTC MAC:  " << std::hex << std::setfill('0')
	      << "00:00:" << std::setw(2) << (int)evbPartition << ":00:00:" << std::setw(2)
	      << (int)evbMAC << std::dec << std::setfill(' ');
	macSs << "\nIdle Packet Words: " << (int)dtc->ReadEVBIdlePacketWordCount()
	      << " (8-byte words, 0x915C[31:16])";
	macSs << "\nInterpacket Gap:   " << (int)dtc->ReadEVBInterpacketGap()
	      << " GbE TX clocks (0x915C[15:8])";
	macSs << "\nIdle Burst:        " << (int)dtc->ReadEVBIdleBurst()
	      << " per dest window (0x9170[15:0])";
	macSs << "\nEVB Link:          " << (evbLinkEn.TransmitEnable ? "Tx OK" : "Tx OFF")
	      << "     " << (evbLinkEn.ReceiveEnable ? "Rx OK" : "Rx OFF") << "   CDR "
	      << (evbCDRLock ? "LOCKED" : "Not Locked");
	if(!evbCDRLock)
		macSs << " (link-7 reset attempted " << evbLinkResetAttempts << "/"
		      << MAX_EVB_LINK_RESET_ATTEMPTS << "x)";
	else if(evbLinkResetAttempts > 0)
		macSs << " (locked after " << evbLinkResetAttempts << " link-7 reset(s))";
	macSs << "\n";
	if(!evbCDRLock)
	{
		const uint32_t done = dtc->ReadSERDESResetDoneRaw();
		const uint32_t pll  = dtc->ReadSERDESPLLLockedRaw();
		if(evbLink7TransceiverReady(done, pll))
			macSs
			    << "Transceiver is healthy (0x9138 link-7 bits and 0x9128 bit 7 all 1) "
			       "but "
			       "the 64b/66b link never locked: keep this bitfile loaded and hand the "
			       "register dump below to firmware.\n";
		else
			macSs << "Link-7 transceiver not ready (0x9138=0x" << std::hex << done
			      << ", 0x9128=0x" << pll << std::dec << "): clocking fault.\n";
	}
	macSs << "\n=== EVB link-7 registers (per DTC, before/after each reset attempt) ===\n"
	      << linkSs.str();

	__SET_ARG_OUT__("Result",
	                macSs.str() + std::string("\n") +
	                    dtc->FormatEVBLocalParitionIDMACIndex() + std::string("\n") +
	                    dtc->FormatEVBClusterInfo());
}  //end EVBInit()

//========================================================================
void DTCFrontEndInterface::EVBStatus(__ARGS__)
{
	auto               dtc = getDTC();
	std::ostringstream o;

	auto evbLinkEnable = dtc->ReadLinkEnabled(DTCLib::DTC_Link_ID::DTC_Link_EVB);
	bool evbCDRLock    = dtc->ReadSERDESRXCDRLock(DTCLib::DTC_Link_ID::DTC_Link_EVB);

	o << "=== EVB Configuration ===\n";
	o << "  EVB Link:           Tx "
	  << (evbLinkEnable.TransmitEnable ? "OK" : "Not Enabled") << "     Rx "
	  << (evbLinkEnable.ReceiveEnable ? "OK" : "Not Enabled") << "   CDR "
	  << (evbCDRLock ? "LOCKED" : "Not Locked") << "\n";
	int dtcId   = dtc->ReadDTCID();
	int partId  = dtc->ReadEVBLocalParitionID();
	int macAddr = dtc->ReadEVBLocalMACAddress();
	int sNode   = dtc->ReadEVBStartNode();
	o << "  DTC ID:             0x" << std::hex << dtcId << " (" << std::dec << dtcId
	  << ")\n";
	// EVB Mode (0x9154 [23:16]) not currently implemented in hardware — reserved for future use
	// o << "  EVB Mode:           " << (int)dtc->ReadEVBMode() << "\n";
	o << "  Partition ID:       0x" << std::hex << partId << " (" << std::dec << partId
	  << ")\n";
	o << "  Local MAC Address:  0x" << std::hex << macAddr << " (" << std::dec << macAddr
	  << ")\n";
	o << "  Expected DTC MAC:   " << std::hex << std::setfill('0')
	  << "00:00:" << std::setw(2) << partId << ":00:00:" << std::setw(2) << macAddr
	  << std::dec << std::setfill(' ') << "\n";
	o << "  Start Node:         0x" << std::hex << sNode << " (" << std::dec << sNode
	  << ")\n";
	o << "  Num Dest Nodes:     " << (int)dtc->ReadEVBNumberOfDestinationNodes() << "\n";
	const double gbeTxClkPeriodNs = 6.4;  // 156.25 MHz TXUSRCLK2
	int          deadTime         = dtc->ReadEVBDeadTime();
	o << "  Dead Time per Dest: 0x" << std::hex << deadTime << " (" << std::dec
	  << deadTime << " txGbE clks = " << std::fixed << std::setprecision(1)
	  << (deadTime * gbeTxClkPeriodNs) << " ns)\n";
	int ipg = dtc->ReadEVBInterpacketGap();
	o << "  Interpacket Gap:    0x" << std::hex << ipg << " (" << std::dec << ipg
	  << " txGbE clks = " << std::fixed << std::setprecision(1)
	  << (ipg * gbeTxClkPeriodNs) << " ns)\n";
	int idleWords = dtc->ReadEVBIdlePacketWordCount();
	int idleBurst = dtc->ReadEVBIdleBurst();
	o << "  Idle Packet Words:  " << idleWords << " (8-byte words, 0x915C[31:16])\n";
	o << "  Idle Burst:         " << idleBurst << " per dest window (0x9170[15:0])\n";
	{
		// 0x9104: the firmware cuts chunks and records at the DMA maximum, so the cap decides
		// when a subevent is split and what the largest FAFA chunk can be (hw agent 2026-10-05)
		const uint16_t dmaMaxBytes   = dtc->ReadTriggerDMATransferLength();
		const uint16_t dmaMinBytes   = dtc->ReadMinDMATransferLength();
		const int      chunkCapWords = static_cast<int>(dmaMaxBytes / 8) - 2;
		o << "  DMA size (0x9104):  max 0x" << std::hex << dmaMaxBytes << std::dec << " ("
		  << dmaMaxBytes << " B), min 0x" << std::hex << dmaMinBytes << std::dec << " ("
		  << dmaMinBytes << " B) => chunk cap " << chunkCapWords << " words, record cap "
		  << (dmaMaxBytes - 8) << " B\n";
		const uint32_t localChunkCapRegister = dtc->ReadEVBLocalChunkCapRegister();
		const uint16_t localChunkCapWords =
		    dtc->ReadEVBLocalChunkCap(localChunkCapRegister);
		{
			const uint32_t remoteChunkControl = dtc->ReadEVBRemoteChunkControl();
			o << "  Remote chunk control (0x917C): 0x" << std::hex << std::setw(8)
			  << std::setfill('0') << remoteChunkControl << std::dec << std::setfill(' ')
			  << " = hold " << (remoteChunkControl >> 16) << " clocks, min remote chunk "
			  << (remoteChunkControl & 0xFFFFu)
			  << " words (build 3+; reset 0x04000080)\n";
		}
		o << "  Self chunk cap (0x9178): " << localChunkCapWords << " words"
		  << (localChunkCapWords == 0 ? " (0 = whole-record self chunks)" : "")
		  << (localChunkCapWords >= 1 && localChunkCapWords <= 31 ? " (1..31 act as 32)"
		                                                          : "")
		  << " (reset value 1024)\n";
		o << "  Second credit read (0x9178 bit 16): "
		  << (dtc->ReadEVBSecondCreditRead(localChunkCapRegister) ? "ON" : "off")
		  << " (0x9178 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		  << localChunkCapRegister << std::dec << std::setfill(' ') << ")\n";
		o << "  Short last frame (0x9178 bit 17): "
		  << (dtc->ReadEVBShortLastFrame(localChunkCapRegister) ? "ON" : "off") << "\n";
		o << "  Measured window (0x9178 bit 18): "
		  << (dtc->ReadEVBMeasuredWindow(localChunkCapRegister) ? "ON" : "off") << "\n";
		o << "  Aligned start (0x9178 bit 19): "
		  << (dtc->ReadEVBAlignedStart(localChunkCapRegister) ? "ON" : "off") << "\n";
		o << "  Marker fill (0x9178 bit 20): "
		  << (dtc->ReadEVBMarkerFill(localChunkCapRegister) ? "ON" : "off") << "\n";
		o << "  Deep prefetch (0x9178 bit 21): "
		  << (dtc->ReadEVBDeepPrefetch(localChunkCapRegister) ? "ON" : "off") << "\n";
		o << "  Clock markers per send window (0x9178[23:22]): "
		  << static_cast<unsigned>(
		         dtc->ReadEVBMarkersPerSendWindow(localChunkCapRegister))
		  << "\n";
		o << "  Missing clock markers since SoftReset (0x92BC): "
		  << dtc->ReadEVBMissingClockMarkerCountFull() << "\n";
		o << "  Marker delay (0x92B8[8:0], 5 ns steps): " << dtc->ReadEVBMarkerDelay()
		  << "\n";
		o << "  Planning gap (0x92C4[9:0], 10GbE transmit clocks): "
		  << dtc->ReadEVBPlanningGap() << "\n";
	}
	{
		// Rate arithmetic: an idle frame = (4 + words) beats + gap beats at 156.25 MHz.
		const int    beatsPerIdle = 4 + idleWords + ipg;
		const double maxPps       = 156.25e6 / beatsPerIdle;
		o << "  Idle frame beats:   " << beatsPerIdle << " (4 header + " << idleWords
		  << " payload + " << ipg << " gap)"
		  << " => max " << std::fixed << std::setprecision(2) << (maxPps / 1e6)
		  << " Mpps at 156.25 MHz\n";
		o << "  To fill a window back-to-back: burst >= "
		  << "(EWMs x marker_period_beats) / " << beatsPerIdle << "\n";
	}
	o << "\n";

	uint32_t evbErrorStatus = 0;
	try
	{
		evbErrorStatus = getDTC()->ReadEventBuilderErrorFlagsRaw();
	}
	catch(const std::exception& readError)
	{
		__FE_SS__ << "Error reading EVB error/status register 0x9370: "
		          << readError.what();
		__SS_THROW__;
	}

	// CFO link sticky errors are cleared by DTC Soft Reset, so they have to be read here,
	// at the end of a run, before the next run's Soft Reset wipes them.
	{
		auto        dtc                  = getDTC();
		uint32_t    cfoLinkErrorRegister = dtc->ReadCFOLinkErrorRegister();
		uint32_t    cfoCDCDiagnostic     = dtc->ReadCFOCDCDiag();
		std::string cfoLinkStickyErrors;
		if(dtc->ReadCFORTF40MHzPhaseShiftError(cfoLinkErrorRegister))
			cfoLinkStickyErrors += " RTFPhase";
		if(dtc->ReadCFOIllegalMarkerTimingError(cfoLinkErrorRegister))
			cfoLinkStickyErrors += " RTFMarker";
		if(dtc->ReadCFOEventStartMarkerTxError(cfoLinkErrorRegister))
			cfoLinkStickyErrors += " TxEventStartMarker";
		if(dtc->ReadCFOClockMarkerTxError(cfoLinkErrorRegister))
			cfoLinkStickyErrors += " TxClockMarker";
		if(dtc->ReadCFORxToTxDataCorruptionError(cfoLinkErrorRegister))
			cfoLinkStickyErrors += " Rx-to-Tx";
		if(dtc->ReadRXCDRUnlockCount(DTCLib::DTC_Link_CFO))
			cfoLinkStickyErrors += " CDRUnlock";
		if(dtc->ReadJitterAttenuatorUnlockCount())
			cfoLinkStickyErrors += " JAUnlock";
		if(dtc->ReadJitterAttenuatorRecoveredClockLOSCount())
			cfoLinkStickyErrors += " JARecoveredClockLOS";
		if(dtc->ReadJitterAttenuatorExternalClockLOSCount())
			cfoLinkStickyErrors += " JAExternalClockLOS";
		if(dtc->ReadRXCFOLinkEventStartCharacterErrorCount())
			cfoLinkStickyErrors += " EvtStartCharacter";
		if(dtc->ReadRXCFOLink40MHzCharacterErrorCount())
			cfoLinkStickyErrors += " 40MHzCharacter";
		if((cfoCDCDiagnostic >> 16) & 0xFFFF)
			cfoLinkStickyErrors += " Parity";
		if(cfoCDCDiagnostic & 0xFFFF)
			cfoLinkStickyErrors += " BatchSlip";

		o << "=== CFO Link Sticky Error Check (cleared by DTC Soft Reset) ===\n";
		if(cfoLinkStickyErrors.empty())
			o << "  CFO link sticky errors: NONE since the last DTC Soft Reset.\n";
		else
			o << "  ERROR: CFO link sticky errors since the last DTC Soft Reset:"
			  << cfoLinkStickyErrors
			  << ". The CFO link sync was disturbed; events may be missing at the ROC "
			     "input.\n";
		o << "\n" << getCFORTFSettingsStatusAndErrors() << "\n";
	}

	o << "=== EVB Errors / Status (0x9370) ===\n";
	o << "  Raw register: 0x" << std::hex << std::right << std::setfill('0')
	  << std::setw(8) << evbErrorStatus << std::dec << std::setfill(' ') << "\n";
	for(const auto& line : DTCLib::DecodeEVBErrorStatus(evbErrorStatus))
		o << "  " << line << "\n";
	const bool rxStatsCollision = (evbErrorStatus >> 7) & 1u;
	if(rxStatsCollision)
		o << "  *** Bit 7 set: bit 1 and the Rx-type BRAM rows/rates on this DTC are "
		     "unreliable "
		     "(RX bookkeeping collision). Use word-count parity for loss. ***\n";
	// Frames the switch delivered here although addressed to another DTC (hw agent 2026-10-13).
	// Non-zero means the switch is flooding unicast: its MAC table does not hold the DTC
	// addresses (the DTCs never send frames the switch would learn from, or the entries aged
	// out).  Flooded frames compete for the same egress port as real traffic.
	if(evbHasRetransmission(dtc))
	{
		const uint16_t illegalDestCount = dtc->ReadEVBRxIllegalDestCount();
		o << "  Foreign frames received (0x9180, dest MAC not ours): " << illegalDestCount
		  << (illegalDestCount == 0xFFFF ? " (saturated)" : "")
		  << (illegalDestCount ? "  <- switch is flooding unicast to this port" : "")
		  << "\n";
	}
	o << "\n";

	o << "=== EVB Retransmission (0x9174 SoftReset clear, 16-bit wrap) ===\n";
	if(evbHasRetransmission(dtc))
	{
		unsigned peersRequestingResend = 0;
		o << formatEVBRetransmission(dtc, "  ", peersRequestingResend);
		o << "  Served on a DTC should equal requested on the DTCs it sends to. Bit 1 "
		     "with\n"
		     "  bit 27 clear and no resend_req pending = frames lost and all "
		     "recovered.\n";
	}
	else
		o << "  Not in this bitfile (retransmission starts with 0xd6100291).\n";
	o << "\n";

	// Staging slot health (hw agent 2026-10-26): read once per DTC after a run.  Bit 9 on
	// 0x9370 is expected to stay clear once the slot fix is in; 0x9260 says why if not.
	o << "=== EVB Staging Slot Health (0x9260, SoftReset clear) ===\n";
	if(evbHasRetransmission(dtc))
	{
		try
		{
			o << dtc->FormatEVBSlotHealthText(dtc->ReadEVBSlotHealth(), "  ");
			o << "  Read with 0x9370 bit 9 on the same DTC: bit 9 clear + nothing here = "
			     "fix held.\n";
			// Two newer diagnostics the hardware agent reads after every run; raw, with the one
			// field whose meaning is known so far.  Both are SoftReset-clear, so this post-run
			// EVB Status is the record of them before the next sequence resets the DTC.
			const uint32_t rxBadEnd     = dtc->ReadEVBRxBadEndRaw();
			const uint32_t txRewindDiag = dtc->ReadEVBTxRewindDiagRaw();
			// hw agent 2026-11-09: the layout of 0x9264 depends on the bitfile of this DTC;
			// refused_whole_frames is normal recovery, not an error
			o << "  0x9264 (RX bad-end verdict) = 0x" << std::hex << std::setw(8)
			  << std::setfill('0') << rxBadEnd << std::dec << std::setfill(' ') << ": "
			  << DTCLib::DTC_Registers::FormatEVBRxBadEndText(
			         DTCLib::DTC_Registers::DecodeEVBRxBadEnd(rxBadEnd,
			                                                  dtc->ReadDesignDateRaw()))
			  << "\n";
			o << "  0x9268 (TX rewind diag) = 0x" << std::hex << std::setw(8)
			  << std::setfill('0') << txRewindDiag << std::dec << std::setfill(' ')
			  << ": burst-table misses on rewind [31:24] = "
			  << ((txRewindDiag >> 24) & 0xFFu)
			  << (((txRewindDiag >> 24) & 0xFFu)
			          ? "  <- continuation count word skipped on this sender"
			          : "")
			  << "\n";
		}
		catch(const std::exception& e)
		{
			o << "  read failed: " << e.what() << "\n";
		}
	}
	else
		o << "  Not in this bitfile.\n";
	o << "\n";

	// TX packet history (hw agent 2026-10-13/14): the log freezes on the first retransmission
	// request, so a frozen status after a run points at the packets on the wire at the drop.
	// It is a 1024-entry ring; once full the count stays at 1023 and the entries start at the
	// oldest survivor, so the LAST entry read is the packet just before the freeze.  The read
	// pointer only rewinds on SoftReset: the log can be walked once per run.  By default the
	// entries are read only when the log is frozen; the input forces a read either way.
	o << "=== EVB TX Packet History (0x925C status, 0x91F0 entries) ===\n";
	if(evbHasRetransmission(dtc))
	{
		const std::string readEntriesInput = __GET_ARG_IN__(
		    "Read TX History Entries (0x91F0; advances the hardware pointer, Default := "
		    "only "
		    "when frozen)",
		    std::string,
		    "");
		const bool forceReadEntries =
		    !readEntriesInput.empty() && readEntriesInput != "Default" &&
		    readEntriesInput != "0" && readEntriesInput != "false";
		try
		{
			const uint32_t statusRaw = dtc->ReadEVBTxHistoryStatus();
			const bool     frozen    = (statusRaw >> 31) & 1u;
			if(statusRaw == 0xFFFFFFFFu)
				o << "  0x925C reads 0xFFFFFFFF: not in this bitfile.\n";
			else
			{
				const auto history = dtc->ReadEVBTxHistory(frozen || forceReadEntries);
				o << dtc->FormatEVBTxHistoryText(history, "  ");
				if(!frozen && !forceReadEntries)
					o << "  (entries left unread so the one walk per run is saved for a "
					     "frozen "
					     "log; set the input to read them anyway)\n";
			}
		}
		catch(const std::exception& e)
		{
			o << "  read failed: " << e.what() << "\n";
		}
	}
	else
		o << "  Not in this bitfile.\n";
	o << "\n";

	o << "=== EVB Pipeline Counters ===\n";
	o << "  Tx EWM Count:                 ";
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		o << (i ? ", " : "")
		  << dtc->ReadTXEventWindowMarkerCount(DTCLib::DTC_ROC_Links[i]);
	o << "\n";
	o << "  Tx Heartbeat Count:           ";
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		o << (i ? ", " : "") << dtc->ReadTXHeartbeatPacketCount(DTCLib::DTC_ROC_Links[i]);
	o << "\n";
	o << "  Tx Data Request Count:        ";
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		o << (i ? ", " : "")
		  << dtc->ReadTXDataRequestPacketCount(DTCLib::DTC_ROC_Links[i]);
	o << "\n";
	o << "  Rx Data Header Count:         ";
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		o << (i ? ", " : "")
		  << dtc->ReadRXDataHeaderPacketCount(DTCLib::DTC_ROC_Links[i]);
	o << "\n";
	o << "  Rx Data Packet Count:         ";
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		o << (i ? ", " : "") << dtc->ReadRXDataPacketCount(DTCLib::DTC_ROC_Links[i]);
	o << "\n";
	o << "  Rx DH Timeout Count:          ";
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		o << (i ? ", " : "") << dtc->ReadReceiveDHTimeoutCount(DTCLib::DTC_ROC_Links[i]);
	o << "\n";

	uint32_t reg9200 = dtc->ReadEVBHighLevelCounters0();
	uint32_t reg9204 = dtc->ReadEVBHighLevelCounters1();
	uint32_t reg9208 = dtc->ReadEVBHighLevelCounters2();
	uint32_t reg920C = dtc->ReadEVBHighLevelCounters3();

	o << "  ROC input words:              " << dtc->ReadEVBROCInputWords(reg9200) << "\n";
	o << "  Self-transfer words:          " << dtc->ReadEVBSelfTransferWords(reg9200)
	  << "\n";
	o << "  DDR FIFO write words:         " << dtc->ReadEVBDDRFIFOWriteWords(reg9204)
	  << "\n";
	o << "  DDR->TX words:                " << dtc->ReadEVBDDRToTXWords(reg9204) << "\n";
	o << "  GBE Rx words:                 " << dtc->ReadEVBGBERXWords(reg920C) << "\n";
	o << "  Buffer manager output words:  "
	  << dtc->ReadEVBBufferManagerOutputWords(reg9208) << "\n";
	o << "  DMA output words:             " << dtc->ReadEVBDMAOutputWords(reg9208)
	  << "\n";
	o << "  Tx Packets sent:              "
	  << dtc->ReadEVBStats(DTCLib::DTC_EVBStatsType_TxPacketCount, 0) << "\n";
	o << "\n";

	o << "=== EVB Stall Time (0x9210-0x9248, user_clk clocks since SoftReset, share of "
	     "timebase) ===\n";
	o << dtc->FormatEVBStallCountersText("  ");
	o << "  Read these after a run, before SoftReset. Credit stall + remote waiting high "
	     "=> credit\n"
	     "  refresh (hw step 2); DDR read busy ~100% with wire busy < 80% => DDR read "
	     "path.\n";
	o << "\n";

	// Live DTC Control (0x9100): shows whether the emulator, autogen DRP, etc. are
	// actually on right now, not just what the setup macro wrote earlier.
	o << "=== DTC Control (0x9100) ===\n";
	o << dtc->FormatDTCControl() << "\n";
	// the register formatter leaves setfill('0') and hex on the stream; reset both so the
	// BRAM table below prints decimal, space-padded columns
	o << std::dec << std::setfill(' ');

	uint8_t startNode = dtc->ReadEVBStartNode();
	uint8_t numNodes  = dtc->ReadEVBNumberOfDestinationNodes();

	static const uint8_t MAX_BRAM_SLOTS = 32;  // BRAM address is 5 bits
	bool                 bramOverflow   = (numNodes > MAX_BRAM_SLOTS);
	uint8_t              bramNodes      = bramOverflow ? MAX_BRAM_SLOTS : numNodes;

	static const char* bramTypeNames[] = {
	    "RxCount",
	    "RxLastSeqTag",
	    "RxMissingPktCnt",
	    "RxByteCount",
	    "RxLastPktArrival",
	    "TxLastSeqTag",
	    "TravelTime",
	    "TxIdleCount",
	    "RxIdleCount",
	};
	static const uint8_t NUM_BRAM_TYPES = 9;

	o << "=== EVB Per-DTC BRAM Stats ===\n";
	o << "  (StartNode=" << (int)startNode << ", NumNodes=" << (int)numNodes << ")\n";
	o << "  Note: RxCount/RxByteCount include idle packets; packed timestamp rows are "
	     "hex.\n";
	if(bramOverflow)
		o << "  *** WARNING: NumNodes=" << (int)numNodes
		  << " exceeds BRAM address limit of " << (int)MAX_BRAM_SLOTS
		  << ". Has 'EVB Init' been run? Showing first " << (int)bramNodes
		  << " slots. ***\n";

	o << std::setw(20) << std::left << "  Type";
	o << "  MAC:";
	for(uint8_t d = 0; d < bramNodes; ++d)
		o << "  #" << std::setw(7) << std::left << (int)(startNode + d);
	o << "\n";

	EVBBRAMSnapshot currentSnapshot;
	currentSnapshot.timestamp = std::chrono::steady_clock::now();

	auto isRxCollisionRow = [](uint8_t type) {
		return type == DTCLib::DTC_EVBStatsType_RxCount ||
		       type == DTCLib::DTC_EVBStatsType_RxMissingPacketCount ||
		       type == DTCLib::DTC_EVBStatsType_RxByteCount ||
		       type == DTCLib::DTC_EVBStatsType_RxIdleCount;
	};

	// The idle rows (TX_IDLE 0x7, RX_IDLE 0x8) are indexed by DTC offset (0..N-1, like every
	// other row) on builds up to 0xd61028a3.  On 0xd6103096 the table read all-zero at those
	// offsets while a raw sweep found the counters at the absolute MAC addresses (0x2..0x7)
	// instead.  Read offset-indexed first; if the whole idle row is zero while RxCount is
	// not, re-read it MAC-indexed and say so, rather than printing a misleading zero row.
	std::string idleRowAddressingNote;
	auto        readIdleRowMacIndexed = [&](uint8_t type, std::vector<uint32_t>& values) {
		for(uint8_t d = 0; d < bramNodes; ++d)
		{
			const uint8_t absoluteMac = static_cast<uint8_t>(startNode + d);
			values[d] =
			    (absoluteMac < MAX_BRAM_SLOTS)
			        ? dtc->ReadEVBStats(DTCLib::DTC_EVBStatsType(type), absoluteMac)
			        : 0u;
		}
	};

	for(uint8_t t = 0; t < NUM_BRAM_TYPES; ++t)
	{
		bool       isCounter = (t == DTCLib::DTC_EVBStatsType_RxCount ||
		                        t == DTCLib::DTC_EVBStatsType_RxMissingPacketCount ||
		                        t == DTCLib::DTC_EVBStatsType_RxByteCount ||
		                        t == DTCLib::DTC_EVBStatsType_TxIdleCount ||
		                        t == DTCLib::DTC_EVBStatsType_RxIdleCount);
		bool       isHex     = !isCounter;  // timestamps, sequence tags
		const bool isIdleRow = (t == DTCLib::DTC_EVBStatsType_TxIdleCount ||
		                        t == DTCLib::DTC_EVBStatsType_RxIdleCount);
		o << "  " << std::setw(18) << std::left
		  << (std::string(bramTypeNames[t]) + (isHex ? "*" : ""));

		std::vector<uint32_t> rowValues(bramNodes, 0u);
		for(uint8_t d = 0; d < bramNodes; ++d)
			rowValues[d] = dtc->ReadEVBStats(DTCLib::DTC_EVBStatsType(t), d);

		if(isIdleRow)
		{
			bool idleRowAllZero    = true;
			bool rxCountAnyNonZero = false;
			for(uint8_t d = 0; d < bramNodes; ++d)
			{
				if(rowValues[d] != 0)
					idleRowAllZero = false;
				auto rxIt = currentSnapshot.values.find(
				    (uint16_t(DTCLib::DTC_EVBStatsType_RxCount) << 8) | d);
				if(rxIt != currentSnapshot.values.end() && rxIt->second != 0)
					rxCountAnyNonZero = true;
			}
			if(idleRowAllZero && rxCountAnyNonZero)
			{
				readIdleRowMacIndexed(t, rowValues);
				bool anyNonZeroByMac = false;
				for(uint8_t d = 0; d < bramNodes; ++d)
					if(rowValues[d] != 0)
						anyNonZeroByMac = true;
				if(anyNonZeroByMac)
					idleRowAddressingNote +=
					    std::string("  NOTE: ") + bramTypeNames[t] +
					    " read 0 at every DTC offset but is live at the absolute MAC "
					    "addresses; this bitfile indexes that row by MAC, not by offset "
					    "(columns shown by MAC).\n";
			}
		}

		for(uint8_t d = 0; d < bramNodes; ++d)
		{
			uint32_t val                                   = rowValues[d];
			currentSnapshot.values[(uint16_t(t) << 8) | d] = val;
			if(isCounter && val == 0xFFFFFFFFu)
				o << "  " << std::setw(10) << std::right << "SATURATED";
			else if(isHex)
				o << "  0x" << std::hex << std::setw(8) << std::right << std::setfill('0')
				  << val << std::dec << std::setfill(' ');
			else
				o << "  " << std::setw(10) << std::right << val;
		}
		if(rxStatsCollision && isRxCollisionRow(t))
			o << "  <- collision; ignore";
		o << "\n";
	}
	o << "  * = packed hex value (timestamps, sequence tags)\n";
	o << idleRowAddressingNote;
	{
		// A DTC never receives from itself: RxCount[self] must be 0.  Report raw if not.
		int selfSlot = macAddr - (int)startNode;
		if(selfSlot >= 0 && selfSlot < (int)bramNodes)
		{
			auto it = currentSnapshot.values.find(
			    (uint16_t(DTCLib::DTC_EVBStatsType_RxCount) << 8) | (uint8_t)selfSlot);
			if(!rxStatsCollision && it != currentSnapshot.values.end() && it->second != 0)
				o << "  *** WARNING: RxCount[self MAC#" << macAddr
				  << "] raw = " << it->second
				  << " (expected 0: a DTC never receives from itself) ***\n";
		}
	}
	o << "\n";

	// Rate calculations from previous snapshot
	static const uint8_t rateTypes[] = {
	    DTCLib::DTC_EVBStatsType_RxCount,
	    DTCLib::DTC_EVBStatsType_RxMissingPacketCount,
	    DTCLib::DTC_EVBStatsType_RxByteCount,
	    DTCLib::DTC_EVBStatsType_TxIdleCount,
	    DTCLib::DTC_EVBStatsType_RxIdleCount,
	};
	static const char* rateTypeNames[] = {
	    "RxPktRate",
	    "RxMissingPktRate",
	    "RxByteRate",
	    "TxIdleRate",
	    "RxIdleRate",
	};
	static const uint8_t NUM_RATE_TYPES = 5;

	double dtSec = 0;
	if(evbBRAMSnapshot_.timestamp != std::chrono::steady_clock::time_point{})
		dtSec = std::chrono::duration<double>(currentSnapshot.timestamp -
		                                      evbBRAMSnapshot_.timestamp)
		            .count();

	o << "=== EVB BRAM Rates (delta " << std::fixed << std::setprecision(3) << dtSec
	  << "s) ===\n";
	if(dtSec <= 0)
	{
		o << "  (No previous sample — run EVB Status again to see rates)\n";
	}
	else
	{
		o << std::setw(20) << std::left << "  Type (/s)";
		o << "  MAC:";
		for(uint8_t d = 0; d < bramNodes; ++d)
			o << "  #" << std::setw(7) << std::left << (int)(startNode + d);
		o << "\n";

		std::ostringstream rateNotes;
		for(uint8_t ri = 0; ri < NUM_RATE_TYPES; ++ri)
		{
			uint8_t t = rateTypes[ri];
			o << "  " << std::setw(18) << std::left << rateTypeNames[ri];

			for(uint8_t d = 0; d < bramNodes; ++d)
			{
				uint16_t key    = (uint16_t(t) << 8) | d;
				auto     prevIt = evbBRAMSnapshot_.values.find(key);
				auto     currIt = currentSnapshot.values.find(key);
				if(prevIt != evbBRAMSnapshot_.values.end() &&
				   currIt != currentSnapshot.values.end())
				{
					if(currIt->second == 0xFFFFFFFFu)
					{
						o << "  " << std::setw(10) << std::right << "SATURATED";
						continue;
					}
					// signed delta: uint32 subtraction would wrap to ~2^32 when prev > curr
					int64_t delta = (int64_t)currIt->second - (int64_t)prevIt->second;
					if(currIt->second == 0)
						delta =
						    0;  // counter is 0 now: assume a reset just happened, rate = 0
					else if(delta < 0)
						rateNotes << "  NOTE: " << rateTypeNames[ri] << " MAC#"
						          << (int)(startNode + d)
						          << " decreased: prev=" << prevIt->second
						          << " curr=" << currIt->second
						          << " (counter went backwards to non-zero)\n";
					double rate = (double)delta / dtSec;
					o << "  " << std::setw(10) << std::right << std::fixed
					  << std::setprecision(1) << rate;
				}
				else
					o << "  " << std::setw(10) << std::right << "N/A";
			}
			if(rxStatsCollision && isRxCollisionRow(t))
				o << "  <- collision; ignore";
			o << "\n";
		}
		o << "  (all rates are raw counts per second)\n";
		o << rateNotes.str();
	}
	o << "\n";

	evbBRAMSnapshot_ = currentSnapshot;

	o << getEVBWireParity();

	__SET_ARG_OUT__("Result", "\n" + o.str());
}  //end EVBStatus()

//========================================================================
// Short readout for the firmware agent's timing-chain and retransmission checks.
// Must be run BEFORE SoftReset after each run so the counters are still live.
// Output is kept well under the ~8172-character log cut so every field reaches the logs.
void DTCFrontEndInterface::EVBTimingChainReadout(__ARGS__)
{
	auto               dtc = getDTC();
	std::ostringstream o;

	auto hex8 = [](uint32_t v) {
		std::ostringstream s;
		s << "0x" << std::hex << std::setw(8) << std::setfill('0') << v;
		return s.str();
	};

	o << "=== EVB Timing Chain Readout ===\n";

	// --- CFO link error flags (0x9398) ---
	const uint32_t cfoLinkError       = dtc->ReadCFOLinkErrorRegister();
	const int      measuredPosition   = (cfoLinkError >> 16) & 7;
	const int      permanentOffset    = cfoLinkError & 7;
	const bool     eventMarkerError   = (cfoLinkError >> 9) & 1;
	const bool     clockMarkerError   = (cfoLinkError >> 10) & 1;
	const bool     illegalMarkerError = (cfoLinkError >> 12) & 1;
	const bool     rxToTxCorruption   = (cfoLinkError >> 13) & 1;
	o << "  0x9398 CFO link error:    " << hex8(cfoLinkError)
	  << "  pos=" << measuredPosition << " offset=" << permanentOffset
	  << " evtMkrErr=" << eventMarkerError << " clkMkrErr=" << clockMarkerError
	  << " illegalMkr=" << illegalMarkerError << " rxTxCorrupt=" << rxToTxCorruption
	  << "\n";

	// --- CFO link marker and heartbeat counters ---
	const uint32_t cfoEventMarkerCount   = dtc->ReadCFOLinkEventWindowMarkerCountRaw();
	const uint32_t cfoHeartbeatCount     = dtc->ReadCFOLinkHeartbeatCountRaw();
	const uint32_t cfoHeartbeatForwarded = dtc->ReadCFOHeartbeatForwardedCountRaw();
	const uint32_t cfoHeartbeatCRCFail   = dtc->ReadCFOHeartbeatCRCFailCountRaw();
	const uint32_t cfoHeartbeatParseIncomplete =
	    dtc->ReadCFOHeartbeatParseIncompleteCountRaw();
	o << "  0xA418 CFO EWM count:     " << (cfoEventMarkerCount & 0xFFFF) << "\n";
	o << "  0x9668 CFO HB count:      " << (cfoHeartbeatCount & 0xFFFF) << "\n";
	o << "  0x966C CFO HB forwarded:  " << (cfoHeartbeatForwarded & 0xFFFF) << "\n";
	o << "  0x96A8 CFO HB CRC fail:   " << (cfoHeartbeatCRCFail & 0xFFFF) << "\n";
	o << "  0x96AC CFO HB incomplete: " << (cfoHeartbeatParseIncomplete & 0xFFFF) << "\n";

	// --- CFO CDC diagnostics (0x9688) ---
	const uint32_t cfoCDCDiag     = dtc->ReadCFOCDCDiag();
	const uint32_t parityMismatch = (cfoCDCDiag >> 16) & 0xFFFF;
	const uint32_t batchSlip      = cfoCDCDiag & 0xFFFF;
	o << "  0x9688 CFO CDC diag:      " << hex8(cfoCDCDiag)
	  << "  parity=" << parityMismatch << " batchSlip=" << batchSlip << "\n";

	// --- Marker delay offset (0x92B8 [8:0]; moved from 0x915C [7:0]) ---
	const uint32_t evbPacketControl = dtc->ReadEVBPacketControlRaw();
	o << "  0x915C EVB pkt ctrl:      " << hex8(evbPacketControl) << "\n";
	o << "  0x92B8 EVB marker delay:  markerDelayOffset=" << dtc->ReadEVBMarkerDelay()
	  << "\n";

	// --- EVB configuration (0x9158) ---
	const uint32_t evbConfiguration = dtc->ReadEVBConfigurationRaw();
	o << "  0x9158 EVB config:        " << hex8(evbConfiguration) << "\n";

	// --- EVB error/status (0x9370) ---
	const uint32_t evbErrorFlags = dtc->ReadEventBuilderErrorFlagsRaw();
	o << "  0x9370 EVB error/status:  " << hex8(evbErrorFlags) << "\n";

	// --- Retransmission (0x9174) ---
	const uint32_t resendCount = dtc->ReadEVBResendCountRaw();
	o << "  0x9174 resend req/served: " << hex8(resendCount)
	  << "  requested=" << (resendCount & 0xFFFF)
	  << " served=" << ((resendCount >> 16) & 0xFFFF) << "\n";

	// --- Travel time row (type 6, 8 sources via 0x9160) ---
	o << "  TravelTime (6.4ns units):";
	for(uint8_t sourceOffset = 0; sourceOffset < 8; ++sourceOffset)
	{
		const uint32_t travelTime =
		    dtc->ReadEVBStats(DTCLib::DTC_EVBStatsType(6), sourceOffset);
		o << "  #" << (int)sourceOffset << "=" << travelTime;
	}
	o << "\n";

	// --- Retransmission refusal registers (0x924C-0x927C, new in 0xd6111191) ---
	o << "  --- Retransmission refusal (first / latest) ---\n";
	const uint32_t firstRefusalHeader   = dtc->ReadEVBRefusedFirst0Raw();
	const uint32_t firstRefusalDetail   = dtc->ReadEVBRefusedFirst1Raw();
	const uint32_t firstRefusalAckIndex = dtc->ReadEVBRefusedFirst2Raw();
	o << "  0x924C first header:  " << hex8(firstRefusalHeader)
	  << "  resendReq=" << ((firstRefusalHeader >> 31) & 1)
	  << " peerEchoSeq=" << ((firstRefusalHeader >> 20) & 0xFF)
	  << " ackPos=" << (firstRefusalHeader & 0xFFFFF) << "\n";
	o << "  0x9250 first detail:  " << hex8(firstRefusalDetail)
	  << "  valid=" << ((firstRefusalDetail >> 31) & 1)
	  << " kind=" << ((firstRefusalDetail >> 30) & 1)
	  << ((firstRefusalDetail >> 30) & 1 ? "(rewind)" : "(ack)")
	  << " ch=" << ((firstRefusalDetail >> 24) & 0x1F)
	  << " ringReadIdx=" << (firstRefusalDetail & 0xFFFFF) << "\n";
	o << "  0x9254 first ack idx: " << hex8(firstRefusalAckIndex)
	  << "  acksRefused=" << ((firstRefusalAckIndex >> 24) & 0xFF)
	  << " ringAckIdx=" << (firstRefusalAckIndex & 0xFFFFF) << "\n";

	const uint32_t latestRefusalHeader   = dtc->ReadEVBRefusedLast0Raw();
	const uint32_t latestRefusalDetail   = dtc->ReadEVBRefusedLast1Raw();
	const uint32_t latestRefusalAckIndex = dtc->ReadEVBLatestRewindRefusalRaw();
	o << "  0x9258 latest header: " << hex8(latestRefusalHeader)
	  << "  resendReq=" << ((latestRefusalHeader >> 31) & 1)
	  << " peerEchoSeq=" << ((latestRefusalHeader >> 20) & 0xFF)
	  << " ackPos=" << (latestRefusalHeader & 0xFFFFF) << "\n";
	o << "  0x9278 latest detail: " << hex8(latestRefusalDetail)
	  << "  valid=" << ((latestRefusalDetail >> 31) & 1)
	  << " kind=" << ((latestRefusalDetail >> 30) & 1)
	  << ((latestRefusalDetail >> 30) & 1 ? "(rewind)" : "(ack)")
	  << " ch=" << ((latestRefusalDetail >> 24) & 0x1F)
	  << " ringReadIdx=" << (latestRefusalDetail & 0xFFFFF) << "\n";
	o << "  0x927C latest ack idx:" << hex8(latestRefusalAckIndex)
	  << "  rewindsRefused=" << ((latestRefusalAckIndex >> 24) & 0xFF)
	  << " ringAckIdx=" << (latestRefusalAckIndex & 0xFFFFF) << "\n";

	__FE_COUT__ << o.str();
	__SET_ARG_OUT__("Result", "\n" + o.str());
}  //end EVBTimingChainReadout()

//========================================================================
// Marker delay offset and send window offset row as plain numbers, for other FE Macros;
// with an input value it writes the marker delay offset first.
void DTCFrontEndInterface::EVBPlanningGapReadOrSet(__ARGS__)
{
	const int planningGapInput = __GET_ARG_IN__(
	    "Planning Gap in 10GbE transmit clocks (0x92C4[9:0]. Reset 254. Default := no "
	    "change)",
	    int,
	    -1);
	const std::string senderControlInput = __GET_ARG_IN__(
	    "Sender Control as hex (0x9178 whole word. Bits [23:22] clock markers per send "
	    "window 0 = 4 1 = 3 2 = 2 3 = 1. Default := no change)",
	    std::string,
	    "");
	if(planningGapInput > 0x3FF)
	{
		__FE_SS__ << "Planning gap " << planningGapInput
		          << " does not fit 0x92C4[9:0]; use 0 to 1023." << __E__;
		__FE_SS_THROW__;
	}

	auto               dtc = getDTC();
	std::ostringstream resultSs;
	resultSs << "EVB planning gap on " << dtc->getDeviceUID() << "\n";

	if(planningGapInput >= 0)
	{
		const int planningGapBefore   = static_cast<int>(dtc->ReadEVBPlanningGap());
		const int planningGapReadBack = static_cast<int>(
		    dtc->SetEVBPlanningGap(static_cast<uint16_t>(planningGapInput)));
		resultSs << "  Wrote 0x92C4 = " << planningGapInput << " (was "
		         << planningGapBefore << ", read back " << planningGapReadBack << ")"
		         << (planningGapReadBack != planningGapInput ? "  (READ BACK DIFFERS)"
		                                                     : "")
		         << "\n";
	}
	if(!senderControlInput.empty() && senderControlInput != "Default")
	{
		const uint32_t senderControl =
		    static_cast<uint32_t>(std::stoul(senderControlInput, nullptr, 0));
		const uint32_t senderControlReadBack =
		    dtc->SetEVBLocalChunkCapRegister(senderControl);
		// 0x9178 [31:24] can read back a count that was not written, so compare [23:0]
		resultSs << "  Wrote 0x9178 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		         << senderControl << " (read back 0x" << std::setw(8)
		         << senderControlReadBack << std::dec << std::setfill(' ') << ")"
		         << ((senderControlReadBack & 0x00FFFFFF) != (senderControl & 0x00FFFFFF)
		                 ? "  (READ BACK DIFFERS)"
		                 : "")
		         << "\n";
	}

	const int      planningGap      = static_cast<int>(dtc->ReadEVBPlanningGap());
	const uint32_t senderControlNow = dtc->ReadEVBLocalChunkCapRegister();
	const int      markersPerSendWindow =
	    static_cast<int>(dtc->ReadEVBMarkersPerSendWindow(senderControlNow));
	__SET_ARG_OUT__("Planning Gap", std::to_string(planningGap));
	__SET_ARG_OUT__("Markers Per Send Window", std::to_string(markersPerSendWindow));
	resultSs << "  Now: 0x92C4 planning gap = " << planningGap << " clocks, 0x9178 = 0x"
	         << std::hex << std::setw(8) << std::setfill('0') << senderControlNow
	         << std::dec << std::setfill(' ')
	         << ", clock markers per send window = " << markersPerSendWindow
	         << " (changes take effect at the next SoftReset)\n";
	__FE_COUT__ << resultSs.str();
	__SET_ARG_OUT__("Result", "\n" + resultSs.str());
}  //end EVBPlanningGapReadOrSet()

//========================================================================
void DTCFrontEndInterface::EVBMarkerDelayReadOrSet(__ARGS__)
{
	const int markerDelayOffsetInput = __GET_ARG_IN__(
	    "Marker Delay Offset (0x92B8[8:0]; 0..300 in 5 ns steps, Default := no change)",
	    int,
	    -1);
	if(markerDelayOffsetInput > 300)
	{
		__FE_SS__ << "Marker delay offset " << markerDelayOffsetInput
		          << " is above the largest value of 0x92B8[8:0]; use 0 to 300." << __E__;
		__FE_SS_THROW__;
	}

	auto               dtc = getDTC();
	std::ostringstream resultSs;
	resultSs << "EVB marker delay on " << dtc->getDeviceUID() << "\n";

	const auto evbLinkEnabledMode =
	    dtc->ReadLinkEnabled(DTCLib::DTC_Link_ID::DTC_Link_EVB);
	const bool evbLinkEnabled =
	    evbLinkEnabledMode.TransmitEnable && evbLinkEnabledMode.ReceiveEnable;
	__SET_ARG_OUT__("EVB Link Enabled", std::string(evbLinkEnabled ? "1" : "0"));
	__SET_ARG_OUT__("EVB Address",
	                std::to_string(static_cast<int>(dtc->ReadEVBLocalMACAddress())));
	__SET_ARG_OUT__("EVB Start Node",
	                std::to_string(static_cast<int>(dtc->ReadEVBStartNode())));
	__SET_ARG_OUT__(
	    "EVB Node Count",
	    std::to_string(static_cast<int>(dtc->ReadEVBNumberOfDestinationNodes())));
	__SET_ARG_OUT__("Markers Per Send Window",
	                std::to_string(static_cast<int>(dtc->ReadEVBMarkersPerSendWindow())));

	if(!evbLinkEnabled)
	{
		// not part of event building (skipped node): nothing is written, also not the 0x9160 address
		__SET_ARG_OUT__("Marker Delay Offset",
		                std::to_string(static_cast<int>(dtc->ReadEVBMarkerDelay())));
		__SET_ARG_OUT__("Offset Row", std::string(""));
		resultSs << "  EVB link is off: not part of event building, nothing written, "
		            "offset row not read.\n";
		__FE_COUT__ << resultSs.str();
		__SET_ARG_OUT__("Result", "\n" + resultSs.str());
		return;
	}

	if(markerDelayOffsetInput >= 0)
	{
		const int markerDelayBefore   = static_cast<int>(dtc->ReadEVBMarkerDelay());
		const int markerDelayReadBack = static_cast<int>(
		    dtc->SetEVBMarkerDelay(static_cast<uint16_t>(markerDelayOffsetInput)));
		resultSs << "  Wrote 0x92B8[8:0]: marker delay offset = "
		         << markerDelayOffsetInput << " (" << markerDelayOffsetInput * 5
		         << " ns; was " << markerDelayBefore << ", read back "
		         << markerDelayReadBack << "; takes effect at the next SoftReset)\n";
	}

	const int markerDelayOffset = static_cast<int>(dtc->ReadEVBMarkerDelay());
	__SET_ARG_OUT__("Marker Delay Offset", std::to_string(markerDelayOffset));

	std::ostringstream offsetRowSs;
	bool               firstOffsetRowValue = true;
	for(const auto& offsetRowValue :
	    dtc->ReadEVBStatsRow(DTCLib::DTC_EVBStatsType_TravelTime))
	{
		offsetRowSs << (firstOffsetRowValue ? "" : " ") << offsetRowValue;
		firstOffsetRowValue = false;
	}
	__SET_ARG_OUT__("Offset Row", offsetRowSs.str());

	resultSs << "  Marker delay offset (0x92B8[8:0]): " << markerDelayOffset << "\n"
	         << "  Offset row (type 0x6 via 0x9160):  " << offsetRowSs.str() << "\n";
	__FE_COUT__ << resultSs.str();
	__SET_ARG_OUT__("Result", "\n" + resultSs.str());
}  //end EVBMarkerDelayReadOrSet()

//========================================================================
// Bench check of the link-7 reset (0x9118 bit 7), steps 1-6 of the verification table in
// EVB3_link7_reset_software_handoff.md.  Verified end to end on 0xd6092496 2026-09-24 21:24,
// both DTCs identical.  This exercises the same
// register writes EVB Init's recovery branch makes, but on a healthy link where that
// branch never runs.  Step 7 (EVB Init on both) is left to the operator.
void DTCFrontEndInterface::ExerciseLink7Reset(__ARGS__)
{
	const bool doSoftResetStep =
	    __GET_ARG_IN__("Include SoftReset step 5 (Default := true)", bool, true);
	int holdSec = __GET_ARG_IN__("Step 5 hold time in seconds (Default := 5)", int, 5);
	if(holdSec < 0 || holdSec > 60)
	{
		__FE_SS__ << "Step 5 hold time must be 0-60 s, got " << holdSec << __E__;
		__FE_SS_THROW__;
	}

	auto dtc = getDTC();

	std::string           peerVisible;
	DTCFrontEndInterface* peerFE =
	    findPeerDTCFrontEnd(deviceIndex_ == 0 ? 1 : 0, peerVisible);
	DTCLib::DTC* peer = (peerFE && peerFE->thisDTC_) ? peerFE->thisDTC_ : nullptr;

	std::ostringstream o;
	int                failures = 0;
	auto               verdict =
	    [&](int step, const std::string& what, bool pass, const std::string& detail) {
		    o << "  Step " << step << " " << (pass ? "PASS" : "FAIL") << ": " << what;
		    if(!detail.empty())
			    o << " -- " << detail;
		    o << "\n";
		    if(!pass)
			    ++failures;
	    };
	auto hex8 = [](uint32_t v) {
		std::ostringstream h;
		h << "0x" << std::hex << std::setw(8) << std::setfill('0') << v;
		return h.str();
	};
	auto link7Locked = [&](DTCLib::DTC* d) {
		return (d->ReadSERDESRXCDRLockStatusRaw() & kLink7Bit) != 0;
	};
	auto dumpBoth = [&](const std::string& label) {
		o << dumpEVBLink7Registers(dtc, label);
		if(peer)
			o << dumpEVBLink7Registers(peer, label + ", peer");
	};

	o << "=== Exercise Link 7 Reset on " << dtc->getDeviceUID()
	  << " (0x9118 bit 7) ===\n";
	o << "  Design version 0x9004: " << hex8(dtc->ReadDesignDateRaw()) << "\n";
	if(peer)
		o << "  Peer: " << peer->getDeviceUID() << "\n";
	else
		o << "  Peer: NOT visible in this FESupervisor ("
		  << (peerVisible.empty() ? "none" : peerVisible)
		  << "); steps 2 and the peer half of 4/6 are skipped.\n";

	// ---- preconditions: run stopped, both locked ----
	const auto linkEn = dtc->ReadLinkEnabled(DTCLib::DTC_Link_ID::DTC_Link_EVB);
	if(linkEn.TransmitEnable)
		o << "  NOTE: EVB TX (0x9114 bit 7) is enabled on this DTC. The handoff says run "
		     "this with the run stopped; continuing, but do not run this during data.\n";
	const bool lockedA0 = link7Locked(dtc);
	const bool lockedB0 = peer ? link7Locked(peer) : false;
	if(!lockedA0 || (peer && !lockedB0))
	{
		o << "  ABORT: precondition failed -- both DTCs must be CDR LOCKED before this "
		     "test. "
		  << dtc->getDeviceUID() << (lockedA0 ? " locked" : " NOT locked");
		if(peer)
			o << ", " << peer->getDeviceUID() << (lockedB0 ? " locked" : " NOT locked");
		o << ". Run EVB Init on both first.\n";
		dumpBoth("precondition");
		__SET_ARG_OUT__("Result", o.str());
		return;
	}

	// ---- step 0: baseline ----
	const uint32_t base9118 = dtc->ReadSERDESResetRaw();
	const uint32_t base9138 = dtc->ReadSERDESResetDoneRaw();
	const uint32_t base9128 = dtc->ReadSERDESPLLLockedRaw();
	const uint32_t base9140 = dtc->ReadSERDESRXCDRLockStatusRaw();
	o << "  Baseline: 0x9118=" << hex8(base9118) << " 0x9138=" << hex8(base9138)
	  << " 0x9128=" << hex8(base9128) << " 0x9140=" << hex8(base9140) << "\n";
	if(base9118 & kLink7Bit)
		o << "  NOTE: 0x9118 bit 7 was already set at baseline (left over from a "
		     "previous "
		     "attempt); it will be cleared by this test.\n";
	dumpBoth("baseline");

	// Everything below holds the level; make sure it is released on any exit.
	struct ReleaseGuard
	{
		DTCLib::DTC* d;
		~ReleaseGuard()
		{
			try
			{
				d->SetEVBLinkSERDESReset(false);
			}
			catch(...)
			{
			}
		}
	} guard{dtc};

	try
	{
		// ---- step 1: assert; reset must reach the link's start-up sequencers ----
		// hw agent 2026-09-24 (bench-verified on 0xd6092496): bit 7 restarts the wizard's
		// TX/RX start-up sequencers, reported by 0x9138 bits 15 and 31.  The sequencers
		// re-pulse the GT resets for microseconds (invisible to a register read) and a
		// locked PLL is never re-reset, so 0x9138 bits 7/23 and 0x9128 bit 7 staying 1 is
		// the correct scope.  The old-build symptom is bits 15/31 NOT dropping.
		dtc->SetEVBLinkSERDESReset(true);
		const uint32_t held9118      = dtc->ReadSERDESResetRaw();
		const uint32_t held9138      = dtc->ReadSERDESResetDoneRaw();
		const uint32_t held9128      = dtc->ReadSERDESPLLLockedRaw();
		const uint32_t kLink7FsmBits = (1u << 15) | (1u << 31);
		const uint32_t kLink7GtBits  = (1u << 7) | (1u << 23);
		const bool     fsmReset      = (held9138 & kLink7FsmBits) == 0;
		const bool     gtHeld        = (held9138 & kLink7GtBits) == kLink7GtBits;
		const bool     pllHeld       = (held9128 & kLink7Bit) != 0;
		verdict(
		    1,
		    "assert bit 7: TX/RX start-up sequencers reset (0x9138 bits 15/31 -> 0), GT "
		    "reset-done (bits 7/23) and PLL (0x9128 bit 7) held at 1",
		    fsmReset && gtHeld && pllHeld,
		    "0x9118=" + hex8(held9118) + " 0x9138=" + hex8(held9138) +
		        " 0x9128=" + hex8(held9128) + " -> sequencers " +
		        (fsmReset ? "reset"
		                  : "NOT reset (old-build behaviour: bit 7 does nothing)") +
		        ", GT " + (gtHeld ? "held" : "dropped (unexpected)") + ", PLL " +
		        (pllHeld ? "held" : "dropped (unexpected)"));

		// ---- step 2: peer loses lock ----
		if(peer)
		{
			// our TX stopped; the peer needs a moment to notice
			const bool peerDropped = pollUntil([&] { return !link7Locked(peer); }, 200);
			verdict(2,
			        "peer 0x9140 bit 7 drops to 0 while we hold reset",
			        peerDropped,
			        "peer 0x9140=" + hex8(peer->ReadSERDESRXCDRLockStatusRaw()));
		}
		else
			o << "  Step 2 SKIP: no peer visible.\n";

		// ---- step 3: ROC links (bits 6:0) untouched ----
		const uint32_t held9140 = dtc->ReadSERDESRXCDRLockStatusRaw();
		const bool     rocOk = ((held9138 & 0x7F7F7F7Fu) == (base9138 & 0x7F7F7F7Fu)) &&
		                       ((held9140 & 0x7Fu) == (base9140 & 0x7Fu));
		verdict(3,
		        "ROC-link bits 6:0 of 0x9138 and 0x9140 unchanged while bit 7 held",
		        rocOk,
		        "0x9138 " + hex8(base9138) + " -> " + hex8(held9138) + ", 0x9140 " +
		            hex8(base9140) + " -> " + hex8(held9140));
		dumpBoth("step 3, bit 7 held");

		// ---- step 4: release and recover ----
		dtc->SetEVBLinkSERDESReset(false);
		const auto t0       = std::chrono::steady_clock::now();
		const bool xcvrBack = pollUntil(
		    [&] {
			    return evbLink7TransceiverReady(dtc->ReadSERDESResetDoneRaw(),
			                                    dtc->ReadSERDESPLLLockedRaw());
		    },
		    20);
		const auto xcvrMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		                        std::chrono::steady_clock::now() - t0)
		                        .count();
		verdict(4,
		        "release: 0x9138 link-7 bits and 0x9128 bit 7 back to 1 within 20 ms",
		        xcvrBack,
		        std::to_string(xcvrMs) +
		            " ms, 0x9138=" + hex8(dtc->ReadSERDESResetDoneRaw()) +
		            " 0x9128=" + hex8(dtc->ReadSERDESPLLLockedRaw()));

		const auto t1      = std::chrono::steady_clock::now();
		const bool lockedA = pollUntil([&] { return link7Locked(dtc); }, 200);
		const auto lockMsA = std::chrono::duration_cast<std::chrono::milliseconds>(
		                         std::chrono::steady_clock::now() - t1)
		                         .count();
		verdict(4,
		        "release: this DTC 0x9140 bit 7 back to 1 within 200 ms",
		        lockedA,
		        std::to_string(lockMsA) + " ms");
		if(peer)
		{
			const auto t2      = std::chrono::steady_clock::now();
			const bool lockedB = pollUntil([&] { return link7Locked(peer); }, 200);
			const auto lockMsB = std::chrono::duration_cast<std::chrono::milliseconds>(
			                         std::chrono::steady_clock::now() - t2)
			                         .count();
			verdict(4,
			        "release: peer 0x9140 bit 7 back to 1 within 200 ms",
			        lockedB,
			        std::to_string(lockMsB) + " ms");
		}
		dumpBoth("step 4, released");

		// ---- step 5: SoftReset clears the level ----
		// hw agent 2026-09-24 (bench-verified on 0xd6092496): the register block's SoftReset
		// branch zeroes 0x9118, so a SoftReset releases bit 7 and the link comes back on its
		// own.  (The handoff originally said the opposite; corrected.)  EVB Init's
		// unconditional clear at start stays as belt-and-braces.
		if(doSoftResetStep)
		{
			dtc->SetEVBLinkSERDESReset(true);
			o << "  Step 5: bit 7 asserted, holding " << holdSec << " s ...\n";
			sleep(holdSec);
			dtc->SoftReset();
			usleep(100000);
			const uint32_t after9118 = dtc->ReadSERDESResetRaw();
			const bool     cleared   = (after9118 & kLink7Bit) == 0;
			const bool     lockedNow = link7Locked(dtc);
			verdict(5,
			        "SoftReset with bit 7 held: 0x9118 bit 7 cleared by SoftReset and "
			        "link back",
			        cleared && lockedNow,
			        "0x9118=" + hex8(after9118) +
			            ", 0x9140=" + hex8(dtc->ReadSERDESRXCDRLockStatusRaw()) +
			            (cleared ? ""
			                     : " (bit 7 STILL SET after SoftReset -- unexpected on "
			                       "this build)"));
			dumpBoth("step 5, after SoftReset, bit 7 still held");

			// ---- step 6: release, recover as in 4 ----
			dtc->SetEVBLinkSERDESReset(false);
			const bool xcvr6 = pollUntil(
			    [&] {
				    return evbLink7TransceiverReady(dtc->ReadSERDESResetDoneRaw(),
				                                    dtc->ReadSERDESPLLLockedRaw());
			    },
			    20);
			const bool lockA6 = pollUntil([&] { return link7Locked(dtc); }, 200);
			bool       lockB6 = true;
			if(peer)
				lockB6 = pollUntil([&] { return link7Locked(peer); }, 200);
			verdict(6,
			        "release after step 5: transceiver back, this DTC and peer re-locked",
			        xcvr6 && lockA6 && lockB6,
			        std::string("xcvr ") + (xcvr6 ? "ok" : "NOT ready") + ", this " +
			            (lockA6 ? "locked" : "NOT locked") + ", peer " +
			            (peer ? (lockB6 ? "locked" : "NOT locked") : "n/a"));
			dumpBoth("step 6, released");
		}
		else
			o << "  Steps 5-6 SKIPPED by input.\n";
	}
	catch(const std::exception& e)
	{
		o << "  ERROR during test: " << e.what() << "\n  (bit 7 released by guard)\n";
		++failures;
	}

	// guard releases bit 7 here as well; confirm and report final state
	const uint32_t final9118 = dtc->ReadSERDESResetRaw();
	o << "  Final 0x9118=" << hex8(final9118)
	  << (final9118 & kLink7Bit ? "  *** bit 7 STILL SET -- clear it by hand ***"
	                            : "  (bit 7 clear)")
	  << "\n";
	o << "\n=== "
	  << (failures ? std::to_string(failures) + " step(s) FAILED" : "ALL steps PASSED")
	  << " on " << dtc->getDeviceUID() << " ===\n";
	o << "Step 7 (EVB Init on both DTCs) and step 8 are manual; run EVB Init on both "
	     "now.\n";

	__FE_COUT__ << o.str();
	__SET_ARG_OUT__("Result", o.str());
}  //end ExerciseLink7Reset()

//========================================================================
// Pure-idle link test knobs (hw agent 2026-10-07).  Idle frames have fixed contents and a
// per-destination sequence with nothing upstream of the TX FSM, so size and rate can be
// swept to find where the switch drops frames.  Window length is a build constant of
// 4 CFO markers at 254 clocks = 1016 txgbeclk clocks (6.5 us); one idle occupies about
// words + 5 + gap beats of 6.4 ns.
void DTCFrontEndInterface::SetupEVBIdlePackets(__ARGS__)
{
	const int idleWordsInput = __GET_ARG_IN__(
	    "Idle Payload Words (8-byte words, keep 12..197, Default := no change)", int, -1);
	const int gapInput = __GET_ARG_IN__(
	    "Interpacket Gap in GbE TX clocks (keep >= 12, Default := no change)", int, -1);
	const int idlesPerWindowInput = __GET_ARG_IN__(
	    "Idles per Dest Window (0x9170; 0 or 1 = one, N = up to N, Default := no change)",
	    int,
	    -1);
	const int deadTimeInput = __GET_ARG_IN__(
	    "Dead Time at Window Switch in GbE TX clocks (0x9158[31:16], Default := no "
	    "change)",
	    int,
	    -1);
	const int selfChunkCapInput = __GET_ARG_IN__(
	    "Self Chunk Cap in 8-byte words (0x9178[15:0]; 0 = whole record, reset 1024, "
	    "Default := no change)",
	    int,
	    -1);
	const std::string remoteChunkControlInput = __GET_ARG_IN__(
	    "Remote Chunk Control (0x917C whole word, hex: hold clocks [31:16], min remote "
	    "chunk words [15:0]; reset 0x04000080; build 3+, Default := no change)",
	    std::string,
	    "");
	const bool softResetFirst =
	    __GET_ARG_IN__("SoftReset first (Default := false)", bool, false);
	const int secondCreditReadInput = __GET_ARG_IN__(
	    "Second Credit Read (0x9178[16]; 1 = sender reads its send credit again inside "
	    "its window when it has run out, 0 = off, Default := no change)",
	    int,
	    -1);
	const int markerDelayOffsetInput = __GET_ARG_IN__(
	    "Marker Delay Offset (0x915C[7:0]; 0..255 in 5 ns steps, delays the clock "
	    "markers before the EVB sender sees them, needs a SoftReset after, Default := no "
	    "change)",
	    int,
	    -1);
	const std::string senderControlInput = __GET_ARG_IN__(
	    "Sender Control (0x9178 whole word, hex: self chunk cap [15:0], second credit "
	    "read [16], short last frame [17], measured window [18]; load value 0x00000400, "
	    "Default := no change)",
	    std::string,
	    "");

	auto               dtc = getDTC();
	std::ostringstream o;
	o << "EVB idle packet setup on " << dtc->getDeviceUID() << "\n";

	// the input keeps its old name (saved sequences use it); the delay now lives in 0x92B8[8:0], 0 to 300
	if(markerDelayOffsetInput > 300)
	{
		__FE_SS__ << "Marker delay offset " << markerDelayOffsetInput
		          << " is above the largest value of 0x92B8[8:0]; use 0 to 300." << __E__;
		__FE_SS_THROW__;
	}

	if(secondCreditReadInput > 1)
	{
		__FE_SS__ << "Second credit read input " << secondCreditReadInput
		          << " is not valid; use 0 (off) or 1 (on)." << __E__;
		__FE_SS_THROW__;
	}

	if(deadTimeInput == 0xFFFF)
	{
		__FE_SS__ << "Dead time 0xFFFF is the special one-frame-per-marker mode, not a "
		             "silence length; pick a value below 0xFFFF for the idle sweep."
		          << __E__;
		__FE_SS_THROW__;
	}
	if(idleWordsInput > 0xFFFF || gapInput > 0xFF || idlesPerWindowInput > 0xFFFF ||
	   deadTimeInput > 0xFFFF)
	{
		__FE_SS__
		    << "Input out of register range: idle words and idles per window are 16-bit, "
		       "gap is 8-bit, dead time is 16-bit."
		    << __E__;
		__FE_SS_THROW__;
	}

	if(softResetFirst)
	{
		dtc->SoftReset();
		o << "  SoftReset done before the writes.\n";
	}

	if(idleWordsInput >= 0 || gapInput >= 0)
	{
		const uint16_t idleWords = idleWordsInput >= 0
		                               ? static_cast<uint16_t>(idleWordsInput)
		                               : dtc->ReadEVBIdlePacketWordCount();
		const uint8_t  gap =
		    gapInput >= 0 ? static_cast<uint8_t>(gapInput) : dtc->ReadEVBInterpacketGap();
		dtc->SetEVBPacketControlInfo(idleWords, gap, 0);  // [7:0] is no longer used
		o << "  Wrote 0x915C: idle words = " << idleWords << ", gap = " << (int)gap
		  << "\n";
	}
	if(markerDelayOffsetInput >= 0)
	{
		const int markerDelayBefore   = static_cast<int>(dtc->ReadEVBMarkerDelay());
		const int markerDelayReadBack = static_cast<int>(
		    dtc->SetEVBMarkerDelay(static_cast<uint16_t>(markerDelayOffsetInput)));
		o << "  Wrote 0x92B8[8:0]: marker delay offset = " << markerDelayOffsetInput
		  << " (" << markerDelayOffsetInput * 5 << " ns; was " << markerDelayBefore
		  << ", read back " << markerDelayReadBack
		  << "; takes effect at the next SoftReset)"
		  << (markerDelayReadBack != markerDelayOffsetInput ? "  (READ BACK DIFFERS)"
		                                                    : "")
		  << "\n";
	}
	if(idlesPerWindowInput >= 0)
	{
		dtc->SetEVBIdleBurst(static_cast<uint16_t>(idlesPerWindowInput));
		o << "  Wrote 0x9170: idles per window = " << idlesPerWindowInput << "\n";
	}
	if(deadTimeInput >= 0)
	{
		dtc->SetEVBDeadTime(static_cast<uint16_t>(deadTimeInput));
		o << "  Wrote 0x9158[31:16]: dead time = " << deadTimeInput
		  << " (node fields kept)\n";
	}
	if(selfChunkCapInput >= 0)
	{
		if(selfChunkCapInput > 0xFFFF)
		{
			__FE_SS__ << "Self chunk cap " << selfChunkCapInput
			          << " does not fit 0x9178[15:0]." << __E__;
			__FE_SS_THROW__;
		}
		dtc->SetEVBLocalChunkCap(static_cast<uint16_t>(selfChunkCapInput));
		o << "  Wrote 0x9178[15:0]: self chunk cap = " << selfChunkCapInput
		  << " words (read back " << dtc->ReadEVBLocalChunkCap()
		  << "; live register, no SoftReset needed; 1..31 act as 32)\n";
	}
	if(secondCreditReadInput >= 0)
	{
		dtc->SetEVBSecondCreditRead(secondCreditReadInput == 1);
		const uint32_t localChunkCapRegister = dtc->ReadEVBLocalChunkCapRegister();
		o << "  Wrote 0x9178[16]: second credit read = " << secondCreditReadInput
		  << " (read back 0x9178 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		  << localChunkCapRegister << std::dec << std::setfill(' ') << ")"
		  << (dtc->ReadEVBSecondCreditRead(localChunkCapRegister) !=
		              (secondCreditReadInput == 1)
		          ? "  (READ BACK DIFFERS)"
		          : "")
		  << "\n";
	}
	if(!senderControlInput.empty() && senderControlInput != "Default")
	{
		const uint32_t senderControl =
		    static_cast<uint32_t>(std::stoul(senderControlInput, nullptr, 0));
		const uint32_t readBack = dtc->SetEVBLocalChunkCapRegister(senderControl);
		o << "  Wrote 0x9178 = 0x" << std::hex << std::setw(8) << std::setfill('0')
		  << senderControl << " (read back 0x" << std::setw(8) << readBack << std::dec
		  << std::setfill(' ') << "): self chunk cap "
		  << dtc->ReadEVBLocalChunkCap(readBack) << " words, second credit read "
		  << (dtc->ReadEVBSecondCreditRead(readBack) ? "ON" : "off")
		  << ", short last frame "
		  << (dtc->ReadEVBShortLastFrame(readBack) ? "ON" : "off") << ", measured window "
		  << (dtc->ReadEVBMeasuredWindow(readBack) ? "ON" : "off") << ", aligned start "
		  << (dtc->ReadEVBAlignedStart(readBack) ? "ON" : "off") << ", marker fill "
		  << (dtc->ReadEVBMarkerFill(readBack) ? "ON" : "off") << ", deep prefetch "
		  << (dtc->ReadEVBDeepPrefetch(readBack) ? "ON" : "off")
		  // 0x9178 [31:24] is a read-only count of missing clock markers, not part of what was written
		  << ((readBack & 0x00FFFFFF) != (senderControl & 0x00FFFFFF)
		          ? "  (READ BACK DIFFERS: bit not in this bitfile?)"
		          : "")
		  << "\n";
	}
	if(!remoteChunkControlInput.empty() && remoteChunkControlInput != "Default")
	{
		const uint32_t remoteChunkControl =
		    static_cast<uint32_t>(std::stoul(remoteChunkControlInput, nullptr, 0));
		dtc->SetEVBRemoteChunkControl(remoteChunkControl);
		const uint32_t readBack = dtc->ReadEVBRemoteChunkControl();
		o << "  Wrote 0x917C = 0x" << std::hex << std::setw(8) << std::setfill('0')
		  << remoteChunkControl << " (read back 0x" << std::setw(8) << readBack
		  << std::dec << std::setfill(' ') << "): hold " << (readBack >> 16)
		  << " clocks, min remote chunk " << (readBack & 0xFFFFu) << " words"
		  << (readBack != remoteChunkControl
		          ? "  (READ BACK DIFFERS: register not in this bitfile?)"
		          : "")
		  << "\n";
	}

	// read back and work out what the link will do
	const uint16_t idleWords      = dtc->ReadEVBIdlePacketWordCount();
	const uint8_t  gap            = dtc->ReadEVBInterpacketGap();
	const uint16_t idlesPerWindow = dtc->ReadEVBIdleBurst();
	const uint16_t deadTime       = dtc->ReadEVBDeadTime();
	const int      numberOfNodes  = dtc->ReadEVBNumberOfDestinationNodes();
	const auto evbLinkEnable = dtc->ReadLinkEnabled(DTCLib::DTC_Link_ID::DTC_Link_EVB);

	const double windowClocks =
	    dtc->ReadEVBMarkersPerSendWindow() *
	    254.0;  // CFO markers per send window (0x9178[23:22]) at 254 clocks each
	constexpr double clockNs          = 6.4;  // 156.25 MHz txgbeclk
	const int        beatsPerIdle     = idleWords + 5 + gap;
	const int        idlesThatFit     = static_cast<int>(windowClocks / beatsPerIdle);
	const int        idlesRequested   = idlesPerWindow == 0 ? 1 : idlesPerWindow;
	const int        idlesSent        = std::min(idlesRequested, idlesThatFit);
	const double     windowSeconds    = (windowClocks + deadTime) * clockNs * 1e-9;
	const double     packetsPerSecond = idlesSent / windowSeconds;
	const int        frameBytes       = 24 + 8 * idleWords + 4;

	o << "  Now: idle words = " << idleWords << ", gap = " << (int)gap
	  << ", idles per window = " << idlesPerWindow << ", dead time = " << deadTime
	  << ", dest nodes = " << numberOfNodes << ", EVB link TX "
	  << (evbLinkEnable.TransmitEnable ? "on" : "OFF") << "\n";
	o << "  Frame on the wire: " << frameBytes
	  << " B (24 + 8 x words + FCS); one idle takes ~" << beatsPerIdle
	  << " beats = " << std::fixed << std::setprecision(2)
	  << (beatsPerIdle * clockNs * 1e-3) << " us\n";
	o << "  Window: " << windowClocks << " clocks + " << deadTime
	  << " dead = " << std::setprecision(2) << (windowSeconds * 1e6)
	  << " us; idles per window = min(" << idlesRequested << ", " << idlesThatFit
	  << ") = " << idlesSent << "\n";
	o << "  Rate per direction: " << std::setprecision(1)
	  << (packetsPerSecond * frameBytes * 1e-6) << " MB/s (" << std::setprecision(0)
	  << packetsPerSecond << " frames/s of " << frameBytes << " B)"
	  << (idlesRequested > idlesThatFit ? "  (window is full)" : "") << "\n";

	if(idleWords < 12)
		o << "  WARNING: idle words < 12: frames are runts (never padded); the switch "
		     "drops "
		     "them and the receiver needs 16 beats per frame.\n";
	if(idleWords > 197)
		o << "  WARNING: idle words > 197: over 200 data blocks, so 0x9370 bit 11 fires "
		     "as a "
		     "runaway and no longer means length mismatch.\n";
	if(gap < 12)
		o << "  WARNING: gap < 12 is below the protocol minimum.\n";
	o << "  Next: SoftReset all DTCs together, clear the switch counters, run a fixed "
	     "time, "
	     "freeze with TX disable only (0x9114 bit 7), then compare TxCount and "
	     "TxIdleCount "
	     "with the switch in/out counts and the peer's RxIdleCount (EVB Status).\n";

	__FE_COUT_INFO__ << o.str();
	__SET_ARG_OUT__("Result", o.str());
}  // end SetupEVBIdlePackets()

//========================================================================
// Session-only operator override of the EVB start gate / run-validity sticky-error mask.
// The per-bitfile known-defect list (evbKnownDefectMask) is the recorded, reviewed way to
// exclude a bit; this is the escape hatch for the bench when a new bitfile lands and the
// hardware agent has not yet ruled.  Nothing is written to hardware or to disk.
void DTCFrontEndInterface::SetEVBStartGateIgnoreMask(__ARGS__)
{
	const uint32_t requested = __GET_ARG_IN__(
	    "0x9370 error bits to ignore (hex, Default := 0 = none)", uint32_t, 0);
	const uint32_t applied = requested & DTCLib::EVBDefinedErrorMask;

	std::ostringstream o;
	o << "EVB start-gate ignore mask on " << getDTC()->getDeviceUID() << ": was 0x"
	  << std::hex << evbOperatorIgnoreMask_ << ", now 0x" << applied << std::dec << "\n";
	if(requested != applied)
		o << "  NOTE: only sticky-error bits [15:0] can be ignored; 0x" << std::hex
		  << (requested & ~DTCLib::EVBDefinedErrorMask) << std::dec
		  << " dropped (status bits 16-31 are never part of the gate).\n";
	evbOperatorIgnoreMask_ = applied;

	if(applied)
	{
		o << "  Ignored this session:";
		static const char* const names[] = {
		    "RX_BUF_WRITE_FULL",
		    "RX_SEQ_GAP",
		    "RX_PKT_REJECTED",
		    "DDR_WR_UNDERFLOW",
		    "TX_FSM_FAULT",
		    "CREDIT_VIOLATION",
		    "LOCAL_BAD_HEADER",
		    "RX_STATS_COLLISION",
		    "DDR_RD_BAD_COUNT",
		    "STAGING_WRITE_FULL",
		    "TX_PAYLOAD_UNDERFLOW",
		    "TX_FRAME_MALFORMED",
		    "RX_FRAME_SIZE",
		    "RX_FCS_BAD",
		    "ROC_TAG_SLIP",
		    "ROC_RECORD_SHAPE",
		};
		for(unsigned b = 0; b < 16; ++b)
			if(applied & (1u << b))
				o << " bit " << b << " " << names[b] << ";";
		o << "\n  These bits are still read and printed in every report; only the start "
		     "gate "
		     "and the run-validity line ignore them.\n";
	}
	else
		o << "  Override cleared; only the per-bitfile known-defect list applies.\n";

	const uint32_t buildMask = evbKnownDefectMask(getDTC());
	o << "  Per-bitfile known-defect mask for this DTC (0x9004=0x" << std::hex
	  << getDTC()->ReadDesignDateRaw() << "): 0x" << buildMask << std::dec << "\n";
	o << "  Effective ignore mask at next Start: 0x" << std::hex << (buildMask | applied)
	  << std::dec << "\n";
	if(bufferTestThreadStruct_ && bufferTestThreadStruct_->running_)
		o << "  A buffer test is running; the new value takes effect at its next "
		     "Start.\n";

	__FE_COUT_INFO__ << o.str();
	__SET_ARG_OUT__("Result", o.str());
}  //end SetEVBStartGateIgnoreMask()

//========================================================================
// Wire difference = words the sender staged for the wire minus words the receiver took off
// it, as the counters stand at this instant.  Exact per direction only with two DTCs; with
// more, the sum over all DTCs must be zero.  A snapshot: while data is moving the two sides
// differ by whatever is in flight, so it is loss only once both senders have drained.
std::string DTCFrontEndInterface::getEVBWireParity(void)
{
	const char* const mismatchLabel = "DIFF ";
	std::stringstream o;
	o << "=== EVB Wire Parity (wc_ddr_to_tx sender - wc_gbe_rx receiver, mod 65536, "
	     "snapshot) ===\n";
	if(!parentInterfaceManager_)
	{
		o << "  (no interface manager; cannot see peer DTCs)\n";
		return o.str();
	}

	struct Node
	{
		std::string uid;
		int         mac;
		uint16_t    ddrToTx, gbeRx;
		uint32_t    packetWords;  // full data packet on the sender's build
	};
	std::vector<Node> nodes;
	for(const auto& fe : parentInterfaceManager_->getFEInterfaces())
	{
		auto* dtcFE = dynamic_cast<DTCFrontEndInterface*>(fe.second.get());
		if(!dtcFE || !dtcFE->thisDTC_)
			continue;
		try
		{
			DTCLib::DTC* d = dtcFE->thisDTC_;
			// no register exposes the TX packet size: 186 words before build
			// 0xd6092888 (Sep 28 2026), 128 words from that build on (hw agent)
			const uint32_t designDate = d->ReadDesignDateRaw();
			nodes.push_back({fe.first,
			                 d->ReadEVBLocalMACAddress(),
			                 d->ReadEVBDDRToTXWords(),
			                 d->ReadEVBGBERXWords(),
			                 designDate >= 0xd6092888 ? 128u : 186u});
		}
		catch(const std::exception& e)
		{
			o << "  " << fe.first << ": read error: " << e.what() << "\n";
		}
	}

	uint16_t txSum = 0, rxSum = 0;
	for(const auto& n : nodes)
	{
		o << "  " << std::setw(8) << std::left << n.uid << " MAC 0x" << std::hex << n.mac
		  << std::dec << "  ddr_to_tx=" << std::setw(5) << n.ddrToTx
		  << "  gbe_rx=" << std::setw(5) << n.gbeRx << "\n";
		txSum = static_cast<uint16_t>(txSum + n.ddrToTx);
		rxSum = static_cast<uint16_t>(rxSum + n.gbeRx);
	}
	if(nodes.size() == 2)
	{
		for(size_t s = 0; s < 2; ++s)
		{
			const Node& snd  = nodes[s];
			const Node& rcv  = nodes[1 - s];
			uint16_t    lost = static_cast<uint16_t>(snd.ddrToTx - rcv.gbeRx);
			o << "  " << snd.uid << " -> " << rcv.uid << ": "
			  << (lost ? mismatchLabel : "OK   ") << lost << " words";
			if(lost && lost % snd.packetWords == 0)
				o << "  (= " << lost / snd.packetWords << " full " << snd.packetWords
				  << "-word TX packet" << (lost > snd.packetWords ? "s" : "") << ")";
			o << "\n";
		}
	}
	else if(nodes.size() > 2)
	{
		uint16_t lost = static_cast<uint16_t>(txSum - rxSum);
		o << "  all senders - all receivers: " << (lost ? mismatchLabel : "OK   ") << lost
		  << " words (per-direction needs exactly 2 DTCs)\n";
	}
	else
		o << "  (only " << nodes.size() << " DTC visible in this FESupervisor)\n";
	o << "\n";
	return o.str();
}  //end getEVBWireParity()

//========================================================================
DTCFrontEndInterface* DTCFrontEndInterface::findPeerDTCFrontEnd(int          deviceIndex,
                                                                std::string& visibleList)
{
	visibleList.clear();
	if(!parentInterfaceManager_)
	{
		visibleList = "(no interface manager)";
		return nullptr;
	}
	DTCFrontEndInterface* found = nullptr;
	for(const auto& fe : parentInterfaceManager_->getFEInterfaces())
	{
		auto* dtcFE = dynamic_cast<DTCFrontEndInterface*>(fe.second.get());
		if(!dtcFE || dtcFE == this)
			continue;
		if(!visibleList.empty())
			visibleList += ", ";
		visibleList += fe.first + "(dev " + std::to_string(dtcFE->deviceIndex_) + ")";
		if(!found && dtcFE->deviceIndex_ == deviceIndex)
			found = dtcFE;
	}
	return found;
}  //end findPeerDTCFrontEnd()

//========================================================================
// Refuse to start a Buffer Test on this DTC while another FE's merge thread is
// reading this DTC's DMA through a borrowed handle.
void DTCFrontEndInterface::requireNoMergeReaderOnThisDTC(void)
{
	if(!parentInterfaceManager_)
		return;
	for(const auto& fe : parentInterfaceManager_->getFEInterfaces())
	{
		auto* dtcFE = dynamic_cast<DTCFrontEndInterface*>(fe.second.get());
		if(!dtcFE || dtcFE == this || !dtcFE->bufferTestThreadStruct_)
			continue;
		const auto& s = dtcFE->bufferTestThreadStruct_;
		if(s->running_ && s->mergeMode_ != DetachedMergeMode::Off &&
		   s->otherDTC_ == thisDTC_)
		{
			__FE_SS__ << "'" << fe.first
			          << "' is running a merge Buffer Test that reads this DTC's DMA; "
			             "Halt it there first."
			          << __E__;
			__FE_SS_THROW__;
		}
	}
}  //end requireNoMergeReaderOnThisDTC()

//========================================================================
const char* DTCFrontEndInterface::detachedMergeModeName(DetachedMergeMode m)
{
	switch(m)
	{
	case DetachedMergeMode::EvenOdd:
		return "Merge DTC1 into DTC0 even/odd Events";
	case DetachedMergeMode::Matching:
		return "Merge DTC1 into DTC0 matching Events";
	default:
		return "Off";
	}
}  //end detachedMergeModeName()

//========================================================================
void DTCFrontEndInterface::resetDetachedMergeState(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct)
{
	threadStruct->pendingDTC0_.clear();
	threadStruct->pendingDTC1_.clear();
	threadStruct->haveMergedTag_        = false;
	threadStruct->lastMergedBaseTag_    = 0;
	threadStruct->mergedEventsCount_    = 0;
	threadStruct->unmatchedDTC0Count_   = 0;
	threadStruct->unmatchedDTC1Count_   = 0;
	threadStruct->mergeTimeTotalNs_     = 0;
	threadStruct->mergeTimeMaxNs_       = 0;
	threadStruct->mergedBytesTotal_     = 0;
	threadStruct->pendingDTC0Count_     = 0;
	threadStruct->pendingDTC1Count_     = 0;
	threadStruct->oldestPendingDTC0Tag_ = UINT64_MAX;
	threadStruct->oldestPendingDTC1Tag_ = UINT64_MAX;
}  //end resetDetachedMergeState()

//========================================================================
// Join two owning halves into one self-contained DTC_Event: one event header, then the
// DTC_0 half's subevents, then the DTC_1 half's.  This copy is the benchmarked "final
// topology" merge.  Modeled on DTC::GetEVBDataAsEvents Step 5.
std::shared_ptr<DTCLib::DTC_Event> DTCFrontEndInterface::buildMergedDetachedEvent(
    const DTCLib::DTC_Event& half0, const DTCLib::DTC_Event& half1, uint64_t baseTag)
{
	const size_t hdrSize = sizeof(DTCLib::DTC_EventHeader);
	if(half0.GetEventByteCount() < hdrSize || half1.GetEventByteCount() < hdrSize ||
	   half0.GetSubEvents().empty())
	{
		__SS__ << "Merge: malformed half at base EWT=" << baseTag
		       << " (DTC_0 bytes=" << half0.GetEventByteCount()
		       << ", DTC_1 bytes=" << half1.GetEventByteCount() << ")";
		__SS_THROW__;
	}
	const size_t body0     = half0.GetEventByteCount() - hdrSize;
	const size_t body1     = half1.GetEventByteCount() - hdrSize;
	const size_t eventSize = hdrSize + body0 + body1;
	if(eventSize >= (1u << 24))  // inclusive_event_byte_count is a 24-bit field
	{
		__SS__ << "Merge: merged event of " << eventSize
		       << " bytes exceeds the 24-bit event byte count at base EWT=" << baseTag;
		__SS_THROW__;
	}

	auto event = std::make_shared<DTCLib::DTC_Event>(eventSize);

	const DTCLib::DTC_SubEventHeader* firstSub = half0.GetSubEvents().front().GetHeader();
	DTCLib::DTC_EventHeader           hdr{};
	hdr.inclusive_event_byte_count = eventSize;
	hdr.num_dtcs       = half0.GetSubEvents().size() + half1.GetSubEvents().size();
	hdr.event_tag_low  = static_cast<uint32_t>(baseTag & 0xFFFFFFFF);
	hdr.event_tag_high = static_cast<uint16_t>(baseTag >> 32);
	hdr.event_mode     = firstSub->event_mode;
	hdr.dtc_mac        = firstSub->dtc_mac;
	hdr.partition_id   = firstSub->partition_id;
	hdr.evb_mode       = firstSub->evb_mode;

	uint8_t* buf = static_cast<uint8_t*>(const_cast<void*>(event->GetRawBufferPointer()));
	const auto* raw0 = static_cast<const uint8_t*>(half0.GetRawBufferPointer());
	const auto* raw1 = static_cast<const uint8_t*>(half1.GetRawBufferPointer());
	memcpy(buf, &hdr, hdrSize);
	memcpy(buf + hdrSize, raw0 + hdrSize, body0);
	memcpy(buf + hdrSize + body0, raw1 + hdrSize, body1);
	*event->GetHeader() = hdr;

	event->SetupEvent();
	if(event->IsCorrupt())
	{
		__SS__ << "Merge: merged event failed SetupEvent at base EWT=" << baseTag << " ("
		       << (int)hdr.num_dtcs << " subevents, " << eventSize
		       << " bytes) although both halves validated individually.";
		__SS_THROW__;
	}
	return event;
}  //end buildMergedDetachedEvent()

//========================================================================
void DTCFrontEndInterface::stageDetachedHalf(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct,
    std::shared_ptr<DTCLib::DTC_Event>                                    half,
    bool                                                                  fromDTC1,
    std::vector<MergedDetachedEvent>&                                     mergedOut)
{
	const uint64_t tag     = half->GetEventWindowTag().GetEventWindowTag(true);
	const bool     evenOdd = threadStruct->mergeMode_ == DetachedMergeMode::EvenOdd;
	const char*    side    = fromDTC1 ? "DTC_1" : "DTC_0";

	auto abortWith = [&](const std::string& why) {
		if(fromDTC1)
			++(threadStruct->unmatchedDTC1Count_);
		else
			++(threadStruct->unmatchedDTC0Count_);
		__SS__ << "Merge (" << detachedMergeModeName(threadStruct->mergeMode_)
		       << "): " << side << " delivered EWT=" << tag
		       << " that can never pair: " << why
		       << ". Pending unpaired DTC_0=" << threadStruct->pendingDTC0_.size()
		       << " DTC_1=" << threadStruct->pendingDTC1_.size()
		       << ", merged so far=" << threadStruct->mergedEventsCount_
		       << ", last merged base tag="
		       << (threadStruct->haveMergedTag_
		               ? std::to_string(threadStruct->lastMergedBaseTag_)
		               : std::string("none"))
		       << ". Aborting buffer test.";
		__SS_THROW__;
	};

	if(evenOdd && ((tag & 1) != (fromDTC1 ? 1u : 0u)))
		abortWith(fromDTC1 ? "odd tag expected from DTC_1"
		                   : "even tag expected from DTC_0");

	const uint64_t key = (fromDTC1 && evenOdd) ? tag - 1 : tag;
	if(threadStruct->haveMergedTag_ && key <= threadStruct->lastMergedBaseTag_)
		abortWith("base tag " + std::to_string(key) + " was already merged or passed");

	auto& mine   = fromDTC1 ? threadStruct->pendingDTC1_ : threadStruct->pendingDTC0_;
	auto& theirs = fromDTC1 ? threadStruct->pendingDTC0_ : threadStruct->pendingDTC1_;
	if(mine.count(key))
		abortWith("duplicate half for base tag " + std::to_string(key));

	auto partner = theirs.find(key);
	if(partner == theirs.end())
	{
		mine.emplace(key,
		             DetachedBufferTestThreadStruct::PendingHalf{
		                 half, std::chrono::steady_clock::now()});
		return;
	}

	const auto& half0 = fromDTC1 ? *partner->second.event : *half;
	const auto& half1 = fromDTC1 ? *half : *partner->second.event;

	const auto     t0 = std::chrono::steady_clock::now();
	auto           ev = buildMergedDetachedEvent(half0, half1, key);
	const uint64_t ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
	                        std::chrono::steady_clock::now() - t0)
	                        .count();
	threadStruct->mergeTimeTotalNs_ += ns;
	if(ns > threadStruct->mergeTimeMaxNs_)
		threadStruct->mergeTimeMaxNs_ = ns;
	threadStruct->mergedBytesTotal_ += ev->GetEventByteCount();
	++(threadStruct->mergedEventsCount_);

	const size_t n0 = half0.GetSubEvents().size();
	theirs.erase(partner);
	threadStruct->lastMergedBaseTag_ = key;
	threadStruct->haveMergedTag_     = true;
	mergedOut.push_back({ev, n0, key});
}  //end stageDetachedHalf()

//========================================================================
void DTCFrontEndInterface::mergeDetachedEvents(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct,
    std::vector<std::shared_ptr<DTCLib::DTC_Event>>&                      eventsFromDTC0,
    std::vector<std::shared_ptr<DTCLib::DTC_Event>>&                      eventsFromDTC1,
    std::vector<MergedDetachedEvent>&                                     mergedOut)
{
	for(auto& e : eventsFromDTC0)
		stageDetachedHalf(threadStruct, e, false, mergedOut);
	for(auto& e : eventsFromDTC1)
		stageDetachedHalf(threadStruct, e, true, mergedOut);

	// a half that waited too long, or too many halves piling up, ends the run
	const auto now = std::chrono::steady_clock::now();
	auto       scan =
	    [&](const std::map<uint64_t, DetachedBufferTestThreadStruct::PendingHalf>& pend,
	        bool        pendIsDTC0,
	        const char* reason) -> void {
		for(const auto& [key, ph] : pend)
		{
			const auto ageMs =
			    std::chrono::duration_cast<std::chrono::milliseconds>(now - ph.arrival)
			        .count();
			if(reason == nullptr && ageMs <= threadStruct->pairTimeoutMs_)
				continue;
			threadStruct->unmatchedDTC0Count_ = threadStruct->pendingDTC0_.size();
			threadStruct->unmatchedDTC1Count_ = threadStruct->pendingDTC1_.size();
			const bool evenOdd = threadStruct->mergeMode_ == DetachedMergeMode::EvenOdd;
			const uint64_t expectedPartnerTag =
			    pendIsDTC0 ? (evenOdd ? key + 1 : key) : key;
			__SS__ << "Merge pair " << (reason ? reason : "TIMEOUT")
			       << ": base EWT=" << key << " has waited " << ageMs << " ms for its "
			       << (pendIsDTC0 ? "DTC_1" : "DTC_0") << " half (expected "
			       << (pendIsDTC0 ? "DTC_1" : "DTC_0") << " EWT=" << expectedPartnerTag
			       << "; limit " << threadStruct->pairTimeoutMs_ << " ms, max pending "
			       << threadStruct->pairMaxPending_
			       << "). Pending unpaired DTC_0=" << threadStruct->pendingDTC0_.size()
			       << " (oldest "
			       << (threadStruct->pendingDTC0_.empty()
			               ? std::string("-")
			               : std::to_string(threadStruct->pendingDTC0_.begin()->first))
			       << ") DTC_1=" << threadStruct->pendingDTC1_.size() << " (oldest "
			       << (threadStruct->pendingDTC1_.empty()
			               ? std::string("-")
			               : std::to_string(threadStruct->pendingDTC1_.begin()->first))
			       << "); merged so far=" << threadStruct->mergedEventsCount_
			       << ", last merged base tag="
			       << (threadStruct->haveMergedTag_
			               ? std::to_string(threadStruct->lastMergedBaseTag_)
			               : std::string("none"))
			       << ".\n";
			if(threadStruct->inEVBMode_)
			{
				for(DTCLib::DTC* d : {threadStruct->thisDTC_, threadStruct->otherDTC_})
				{
					if(!d)
						continue;
					try
					{
						const uint32_t err = readEVBBufferTestStatus(d);
						ss << "  " << d->getDeviceUID() << " 0x9370=0x" << std::hex
						   << std::setw(8) << std::setfill('0') << err << std::dec
						   << std::setfill(' ')
						   << ", EVB events released=" << d->GetEVBEventsReleased()
						   << ", open tags=" << d->GetEVBOpenTagCount() << "\n";
						for(const auto& line : DTCLib::DecodeEVBErrorStatus(err))
							ss << "    " << line << "\n";
					}
					catch(const std::exception& e)
					{
						ss << "  " << d->getDeviceUID()
						   << " status read failed: " << e.what() << "\n";
					}
				}
			}
			ss << "Aborting buffer test.";
			__SS_THROW__;
		}
	};
	scan(threadStruct->pendingDTC0_, true, nullptr);
	scan(threadStruct->pendingDTC1_, false, nullptr);
	if(threadStruct->pendingDTC0_.size() > threadStruct->pairMaxPending_)
		scan(threadStruct->pendingDTC0_, true, "OVERFLOW");
	if(threadStruct->pendingDTC1_.size() > threadStruct->pairMaxPending_)
		scan(threadStruct->pendingDTC1_, false, "OVERFLOW");

	threadStruct->pendingDTC0Count_     = threadStruct->pendingDTC0_.size();
	threadStruct->pendingDTC1Count_     = threadStruct->pendingDTC1_.size();
	threadStruct->oldestPendingDTC0Tag_ = threadStruct->pendingDTC0_.empty()
	                                          ? UINT64_MAX
	                                          : threadStruct->pendingDTC0_.begin()->first;
	threadStruct->oldestPendingDTC1Tag_ = threadStruct->pendingDTC1_.empty()
	                                          ? UINT64_MAX
	                                          : threadStruct->pendingDTC1_.begin()->first;
}  //end mergeDetachedEvents()

//========================================================================
void DTCFrontEndInterface::handleMergedDetachedEvents(
    std::vector<MergedDetachedEvent>&                                     merged,
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct)
{
	std::string mfSubject_ = LOCAL_COUT_HDR;
	const bool  evenOdd    = threadStruct->mergeMode_ == DetachedMergeMode::EvenOdd;
	for(auto& m : merged)
	{
		if(threadStruct->exitThread_)
		{
			__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
			break;
		}
		if(m.event->IsCorrupt())
		{
			__SS__ << "Merged event corruption detected at base EWT=" << m.baseTag
			       << ". Aborting buffer test.";
			__SS_THROW__;
		}
		++(threadStruct->eventsCount_);
		const auto& subs = m.event->GetSubEvents();
		for(size_t i = 0; i < subs.size(); ++i)
		{
			const bool fromDTC1 = i >= m.numSubeventsFromDTC0;
			handleDetachedSubevent(subs[i],
			                       threadStruct,
			                       (fromDTC1 && evenOdd) ? 1 : 0 /* tagOffset */,
			                       fromDTC1 ? 1 : 0 /* sourceGroup */);
		}
	}
}  //end handleMergedDetachedEvents()

//========================================================================
std::string DTCFrontEndInterface::getDetachedMergeStatus(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct,
    int                                                                   labelWidth)
{
	std::stringstream o;
	auto kv = [&o, labelWidth](const std::string& label) -> std::stringstream& {
		if(labelWidth > 0)
			o << std::left << std::setw(labelWidth) << (label + ":") << std::right;
		else
			o << label << ":";
		return o;
	};

	kv("Merge Mode") << detachedMergeModeName(threadStruct->mergeMode_);
	if(threadStruct->mergeMode_ == DetachedMergeMode::Off)
	{
		o << __E__;
		return o.str();
	}
	o << " (DTC_1 = " << threadStruct->otherDTCUID_ << ")" << __E__;

	const uint64_t n = threadStruct->mergedEventsCount_;
	kv("Merged Events count") << n << __E__;
	if(n)
	{
		kv("Merged Event avg bytes") << threadStruct->mergedBytesTotal_ / n << __E__;
		kv("Merge time avg / max")
		    << std::fixed << std::setprecision(1)
		    << (threadStruct->mergeTimeTotalNs_ / double(n)) / 1000.0 << " us / "
		    << threadStruct->mergeTimeMaxNs_ / 1000.0 << " us  (total "
		    << threadStruct->mergeTimeTotalNs_ / 1.0e6 << " ms)" << __E__;
		const long long ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(
		        threadStruct->transferEndTime_ - threadStruct->transferStartTime_)
		        .count();
		if(ns > 1000)
		{
			const double rate = n / (ns / 1.0e9);
			kv("Merged Event Rate")
			    << std::fixed << std::setprecision(1)
			    << (rate >= 1000.0 ? rate / 1000.0 : rate)
			    << (rate >= 1000.0 ? " kEvents/s" : " Events/s") << __E__;
		}
	}
	auto tagOrDash = [](uint64_t t) {
		return t == UINT64_MAX ? std::string("-") : std::to_string(t);
	};
	kv("Pending unpaired (DTC_0 / DTC_1)")
	    << threadStruct->pendingDTC0Count_ << " / " << threadStruct->pendingDTC1Count_
	    << "  (oldest tag " << tagOrDash(threadStruct->oldestPendingDTC0Tag_) << " / "
	    << tagOrDash(threadStruct->oldestPendingDTC1Tag_) << "; pair timeout "
	    << threadStruct->pairTimeoutMs_ << " ms)" << __E__;
	kv("Unmatched halves (DTC_0 / DTC_1)") << threadStruct->unmatchedDTC0Count_ << " / "
	                                       << threadStruct->unmatchedDTC1Count_ << __E__;
	return o.str();
}  //end getDetachedMergeStatus()

// //========================================================================
// void DTCFrontEndInterface::ResetEVBLinkRx(__ARGS__)
// {
// 	getDTC()->ResetSERDESRX(DTCLib::DTC_Link_ID::DTC_Link_EVB);
// } //end ResetEVBLinkRx()
// //========================================================================
// void DTCFrontEndInterface::ResetEVBLinkTx(__ARGS__)
// {
// 	getDTC()->ResetSERDESTX(DTCLib::DTC_Link_ID::DTC_Link_EVB);
// } //end ReseResetEVBLinkTxtEVBRx()
// //========================================================================
// void DTCFrontEndInterface::ResetEVBLinkRxTxPLL(__ARGS__)
// {
// 	getDTC()->ResetSERDESPLL(DTCLib::DTC_PLL_ID::DTC_PLL_EVB_TXRX);
// } //end ResetEVBLinkRxTxPLL()

//========================================================================
void DTCFrontEndInterface::SetupCFOInterface(__ARGS__)
{
	__SET_ARG_OUT__(
	    "Result",
	    SetupCFOInterface(
	        __GET_ARG_IN__("Force External CFO Sample Clock Edge (0 for rising-edge, 1 "
	                       "for falling-edge, 2 for auto-find, Default := 0)",
	                       int,
	                       0),
	        __GET_ARG_IN__(
	            "Put DTC in CFO Emulation Mode (Default := false)", bool, false),
	        __GET_ARG_IN__(
	            "Also setup Jitter Attenuator (Default := false)", bool, false),
	        __GET_ARG_IN__("Set Link RX/TX Enable (Default := false)", bool, false),
	        __GET_ARG_IN__(
	            "Enable Auto-generation of Data Request Packets (Default := false)",
	            bool,
	            false),
	        __GET_ARG_IN__("Permanent Offset (-2 to 2, Default := 0)", int, 0),
	        __GET_ARG_IN__("IDELAY Tap Value (0-31, Default := -1 do nothing)", int, -1),
	        __GET_ARG_IN__(
	            "RTF 40MHz Sample Edge (0 for negedge, 1 for posedge, Default := 0)",
	            int,
	            0)));
}  //end SetupCFOInterface()

//========================================================================
std::string DTCFrontEndInterface::SetupCFOInterface(int  forceCFOedge,
                                                    bool useCFOemulator,
                                                    bool alsoSetupJA,
                                                    bool cfoRxTxEnable,
                                                    bool enableAutogenDRP,
                                                    int  permanentOffset /* = 0 */,
                                                    int  idelayTapValue /* = -1 */,
                                                    int  rtfPunchedClockEdge /* = 0 */)
{
	std::stringstream outSs;
	__FE_COUTV__(forceCFOedge);

	getDTC()->DisableCFOEmulation();
	getDTC()->SetExternalCFOSampleEdgeMode(forceCFOedge);  //forceCFOedge is a 2-bit value

	// always enable CFO-RTF offset control (0x9100 bit 6) so measured_RTF_position updates
	//	(the register map names bit 6 "Do Force External CFO Sample Edge")
	getDTC()->SetDoForceExternalCFOSampleEdge(true);

	__FE_COUTV__(useCFOemulator);

	if(useCFOemulator)
	{
		outSs << "Setting up CFO emulator...\n\n";
		getDTC()->SetCFOEmulationMode();

		if(alsoSetupJA)
		{
			//force JA from local osc
			getCFOandDTCRegisters()->SetJitterAttenuatorSelect(0 /* select local osc */,
			                                                   false /* alsoResetJA */);
			for(int i = 0; i < 10; ++i)  //wait for JA to lock before reading
			{
				if(getCFOandDTCRegisters()->ReadJitterAttenuatorLocked())
					break;
				sleep(1);
			}
			outSs << "JA Status = "
			      << getCFOandDTCRegisters()->FormatJitterAttenuatorCSR() << __E__;
		}
	}
	else  //using external CFO!
	{
		outSs << "Setting up external CFO...\n\n";

		if(alsoSetupJA)
		{
			//force JA from RTF
			getCFOandDTCRegisters()->SetJitterAttenuatorSelect(1 /* select RJ45 */,
			                                                   false /* alsoResetJA */);
			for(int i = 0; i < 10; ++i)  //wait for JA to lock before reading
			{
				if(getCFOandDTCRegisters()->ReadJitterAttenuatorLocked())
					break;
				sleep(1);
			}
			outSs << "JA Status = "
			      << getCFOandDTCRegisters()->FormatJitterAttenuatorCSR() << __E__;
		}

		getDTC()->ClearCFOEmulationMode();
	}

	__FE_COUTV__(cfoRxTxEnable);

	if(cfoRxTxEnable)
	{
		getDTC()->EnableReceiveCFOLink();
		getDTC()->EnableTransmitCFOLink();
	}
	else
	{
		getDTC()->DisableReceiveCFOLink();
		getDTC()->DisableTransmitCFOLink();
	}

	__FE_COUTV__(enableAutogenDRP);

	if(enableAutogenDRP)
		getDTC()->EnableAutogenDRP();
	else
		getDTC()->DisableAutogenDRP();

	__FE_COUTV__(permanentOffset);
	getDTC()->SetCFOSamplePermanentOffset(permanentOffset);

	__FE_COUTV__(rtfPunchedClockEdge);
	getDTC()->SetRTFPunchedClockEdge(rtfPunchedClockEdge);

	__FE_COUTV__(idelayTapValue);
	if(idelayTapValue >= 0)
	{
		if(idelayTapValue > 31)
		{
			__SS__ << "IDELAY Tap Value must be 0-31, received " << idelayTapValue;
			__SS_THROW__;
		}
		getDTC()->SetCFOLinkIDelayTap(static_cast<uint8_t>(idelayTapValue));
		outSs << "Set IDELAY Tap Value = " << idelayTapValue << " and loaded\n";
	}

	outSs << getDTC()->FormatDTCControl() << __E__ << getDTC()->FormatCFOLinkError()
	      << __E__;
	__FE_COUT__ << outSs.str();
	return outSs.str();
}  //end SetupCFOInterface()

//========================================================================
void DTCFrontEndInterface::SetCFOEmulatorOnOffSpillEmulation(__ARGS__)
{
	uint64_t startTag = __GET_ARG_IN__(
	    "Starting Event Window Tag (Default or -1 := start from 0 and continue)",
	    uint64_t,
	    -1);
	if(startTag == (uint64_t)-1)  //if DEFAULT, then continue from next tag position
	{
		__FE_COUTV__(next_starting_cfoem_event_window_tag_);
		startTag = next_starting_cfoem_event_window_tag_;
	}
	//else take user input

	__FE_COUTV__(startTag);

	uint32_t numberOfSuperCycles = __GET_ARG_IN__(
	    "Number of 1.4s super cycle repetitions (0 := infinite)", uint32_t);
	__FE_COUTV__(numberOfSuperCycles);

	//setup next tag calculation (245000 events per super cycle: 235K on-spill + 10K off-spill)
	next_starting_cfoem_event_window_tag_ = startTag + numberOfSuperCycles * 245000;
	__FE_COUTV__(next_starting_cfoem_event_window_tag_);

	__SET_ARG_OUT__(
	    "Result",
	    SetCFOEmulatorOnOffSpillEmulation(
	        __GET_ARG_IN__("Enable CFO Emulator (Default := true)", bool, true),
	        __GET_ARG_IN__("Use Detached Buffer Test (Default := false)", uint32_t),
	        numberOfSuperCycles,
	        startTag,
	        __GET_ARG_IN__("Enable Clock Markers (Default := false)", bool, false),
	        __GET_ARG_IN__(
	            "Enable Auto-generation of Data Request Packets (Default := false)",
	            bool,
	            false),
	        __GET_ARG_IN__(
	            "For Detached Buffer Test, Save Binary Data to File (Default: false)",
	            bool),
	        __GET_ARG_IN__("For Detached Buffer Test, Save Binary Data Filename",
	                       std::string),
	        __GET_ARG_IN__("For Detached Buffer Test, Save Subevent Header to Binary "
	                       "File (Default: false)",
	                       bool),
	        __GET_ARG_IN__(
	            "For Detached Buffer Test, Do NOT Reset Counters (Default: false)", bool),
	        __GET_ARG_IN__("For Detached Buffer Test, Skip-by-32 to Emulate Event "
	                       "Building (Default: false)",
	                       bool),
	        __GET_ARG_IN__("For Detached Buffer Test, Payload Packet Threshold for "
	                       "Saving Event (Default: 0)",
	                       uint32_t),
	        __GET_ARG_IN__("For Detached Buffer Test, EVB Mode (Default: false)", bool)));
}  //end SetCFOEmulatorOnOffSpillEmulation()

//========================================================================
// OnOff spill Run Plan is represented as 235K on-spill events and 10K off-spill events
std::string DTCFrontEndInterface::SetCFOEmulatorOnOffSpillEmulation(
    bool               enable,
    bool               useDetachedBufferTest,
    uint32_t           numberOfSuperCycles,
    uint64_t           initialEventWindowTag,
    bool               enableClockMarkers,
    bool               enableAutogenDRP,
    bool               saveBinaryDataToFile,
    const std::string& filename,
    bool               saveSubeventHeadersToDataFile,
    bool               doNotResetCounters,
    bool               skipBy32,
    uint32_t           packetThresholdToSave,
    bool               inEVBMode)
{
	__FE_COUTV__(enable);

	std::stringstream outSs;

	getDTC()->DisableCFOEmulation();
	getDTC()->DisableAutogenDRP();
	if(!enable)  //do not need to apply parameters if disabling
	{
		outSs << "Halted CFO Emulator!" << __E__;
		return outSs.str();
	}
	//else enabling, so apply parameters, then enable

	// EVB requires a coordinated reset of all DTCs before any traffic, not a
	// one-sided reset here that erases sticky diagnostics and desynchronizes credits.
	if(!inEVBMode && !(bufferTestThreadStruct_ && bufferTestThreadStruct_->running_ &&
	                   bufferTestThreadStruct_->inEVBMode_))
		getDTC()->SoftReset();  //to reset event window tag starting point handling

	//ASSUME release buffers is handled by the reading code
	// // release of all the buffers
	// if(!useDetachedBufferTest)
	//	getDevice()->read_release(DTC_DMA_Engine_DAQ, 100);

	if(useDetachedBufferTest)
		initDetachedBufferTest(initialEventWindowTag,
		                       saveBinaryDataToFile,
		                       filename,
		                       saveSubeventHeadersToDataFile,
		                       doNotResetCounters,
		                       skipBy32,
		                       packetThresholdToSave,
		                       inEVBMode);

	//If Event Window duration = 0, this specifies to execute the On/Off Spill emulation of Event Window intervals.
	getDTC()->SetCFOEmulationEventWindowInterval(0);

	__FE_COUTV__(numberOfSuperCycles);
	getDTC()->SetCFOEmulationNumHeartbeats(numberOfSuperCycles);

	__FE_COUTV__(initialEventWindowTag);
	getDTC()->SetCFOEmulationTimestamp(DTCLib::DTC_EventWindowTag(initialEventWindowTag));

	__FE_COUTV__(enableClockMarkers);
	getDTC()->SetCFO40MHzClockMarkerEnable(DTCLib::DTC_Link_ID::DTC_Link_ALL,
	                                       enableClockMarkers);

	__FE_COUTV__(skipBy32);
	if(skipBy32)
		getDTC()->EnableDropDataToEmulateEventBuilding();
	else
		getDTC()->DisableDropDataToEmulateEventBuilding();

	__FE_COUTV__(enableAutogenDRP);
	if(enableAutogenDRP)
		getDTC()->EnableAutogenDRP();
	else
		getDTC()->DisableAutogenDRP();

	getDTC()->EnableReceiveCFOLink();  //enable forwarding if CFO timing link to ROCs

	if(inEVBMode || (bufferTestThreadStruct_ && bufferTestThreadStruct_->running_ &&
	                 bufferTestThreadStruct_->inEVBMode_))
	{
		const auto readiness =
		    requireEVBBufferTestReady(getDTC(), evbOperatorIgnoreMask_);
		__FE_COUT_INFO__ << readiness;
	}

	__COUTT__ << "Enabling CFO Emulation!" << __E__;
	getDTC()->EnableCFOEmulation();

	// Record DTC Control (0x9100) as it is while the emulator runs, so the log shows
	// the live state rather than only the pre-start value.
	{
		std::stringstream ctrlSs;
		ctrlSs << "DTC Control (0x9100) after CFO emulator enable:\n"
		       << getDTC()->FormatDTCControl() << __E__;
		__FE_COUT_INFO__ << ctrlSs.str();
		outSs << ctrlSs.str();
	}

	outSs << "Launched CFO Emulator!" << __E__;
	return outSs.str();
}  //end SetCFOEmulatorOnOffSpillEmulation()

//========================================================================
void DTCFrontEndInterface::SoftwareDataRequest(__ARGS__)
{
	uint64_t when = __GET_ARG_IN__("Event Window Tag", uint64_t);
	//uint8_t link	= __GET_ARG_IN__("LinkIndex", uint8_t);

	//getDTC()->SendDataRequestPacket(DTCLib::DTC_Link_ID(link),
	//				  DTCLib::DTC_EventWindowTag(when),
	//				  true, false); // link, EVT, quiet, debug

	getDTC()->EnableSoftwareDRP();
	getDTC()->SetSoftwareDataRequest(DTCLib::DTC_EventWindowTag(when));

	std::stringstream outSs;
	outSs << "Sent software DR for EVT " << std::hex << when << __E__;
	__SET_ARG_OUT__("Result", outSs.str());

}  // end SoftwareDataRequest()

void DTCFrontEndInterface::PunchedClock(__ARGS__)
{
	auto enable = __GET_ARG_IN__("Enable (Default := true)", bool, true);
	if(enable)
		getDTC()->SetPunchEnable();
	else
		getDTC()->ClearPunchEnable();
}  // end PunchedClock()

//========================================================================

//========================================================================
void DTCFrontEndInterface::SetCFOEmulatorFixedWidthEmulation(__ARGS__)
{
	uint64_t startTag = __GET_ARG_IN__(
	    "Starting Event Window Tag (Default or -1 := start from 0 and continue)",
	    uint64_t,
	    -1);
	if(startTag == (uint64_t)-1)  //if DEFAULT, then continue from next tag position
	{
		__FE_COUTV__(next_starting_cfoem_event_window_tag_);
		startTag = next_starting_cfoem_event_window_tag_;
	}
	//else take user input

	__FE_COUTV__(startTag);

	uint32_t numberOfEventWindowMarkers = __GET_ARG_IN__(
	    "Number of Event Window Markers to generate (0 := infinite)", uint32_t);
	__FE_COUTV__(numberOfEventWindowMarkers);

	//setup next tag calculation
	next_starting_cfoem_event_window_tag_ = startTag + numberOfEventWindowMarkers;
	__FE_COUTV__(next_starting_cfoem_event_window_tag_);

	__SET_ARG_OUT__(
	    "Result",
	    SetCFOEmulatorFixedWidthEmulation(
	        __GET_ARG_IN__("Enable CFO Emulator (Default := true)", bool, true),
	        __GET_ARG_IN__("Use Detached Buffer Test (Default := false)", bool),
	        __GET_ARG_IN__("Fixed-width Event Window Duration (s, ms, us, ns, and clocks "
	                       "allowed) [clocks := 25ns]",
	                       std::string,
	                       "0x44 clocks"),
	        numberOfEventWindowMarkers,
	        startTag,
	        __GET_ARG_IN__("Event Window Mode (Default := 1)", uint64_t, 1),
	        __GET_ARG_IN__("Enable Clock Markers (Default := false)", bool, false),
	        __GET_ARG_IN__(
	            "Enable Auto-generation of Data Request Packets (Default := false)",
	            bool,
	            false),
	        __GET_ARG_IN__(
	            "For Detached Buffer Test, Save Binary Data to File (Default: false)",
	            bool),
	        __GET_ARG_IN__("For Detached Buffer Test, Save Binary Data Filename",
	                       std::string),
	        __GET_ARG_IN__("For Detached Buffer Test, Save Subevent Header to Binary "
	                       "File (Default: false)",
	                       bool),
	        __GET_ARG_IN__(
	            "For Detached Buffer Test, Do NOT Reset Counters (Default: false)", bool),
	        __GET_ARG_IN__("For Detached Buffer Test, Skip-by-32 to Emulate Event "
	                       "Building (Default: false)",
	                       bool),
	        __GET_ARG_IN__("For Detached Buffer Test, Payload Packet Threshold for "
	                       "Saving Event (Default: 0)",
	                       uint32_t),
	        __GET_ARG_IN__("For Detached Buffer Test, EVB Mode (Default: false)", bool)));
}  //end SetCFOEmulatorFixedWidthEmulation()

//========================================================================
std::string DTCFrontEndInterface::SetCFOEmulatorFixedWidthEmulation(
    bool               enable,
    bool               useDetachedBufferTest,
    const std::string& eventDuration,
    uint32_t           numberOfEventWindowMarkers,
    uint64_t           initialEventWindowTag,
    uint64_t           eventWindowMode,
    bool               enableClockMarkers,
    bool               enableAutogenDRP,
    bool               saveBinaryDataToFile,
    const std::string& filename,
    bool               saveSubeventHeadersToDataFile,
    bool               doNotResetCounters,
    bool               skipBy32,
    uint32_t           packetThresholdToSave,
    bool               inEVBMode)
{
	__FE_COUTV__(enable);

	std::stringstream outSs;

	getDTC()->DisableCFOEmulation();
	getDTC()->DisableAutogenDRP();
	if(!enable)  //do not need to apply parameters if disabling
	{
		outSs << "Halted CFO Emulator!" << __E__;
		return outSs.str();
	}
	//else enabling, so apply parameters, then enable

	// 20-Aug-2026: rrivera removing Soft Reset so interaction with CFO Emulator better matches interaction with external CFO
	// getDTC()->SoftReset();  //to reset event window tag starting point handling

	//ASSUME release buffers is handled by the reading code
	// // release of all the buffers
	// if(!useDetachedBufferTest)
	//	getDevice()->read_release(DTC_DMA_Engine_DAQ, 100);

	if(useDetachedBufferTest)
		initDetachedBufferTest(initialEventWindowTag,
		                       saveBinaryDataToFile,
		                       filename,
		                       saveSubeventHeadersToDataFile,
		                       doNotResetCounters,
		                       skipBy32,
		                       packetThresholdToSave,
		                       inEVBMode);

	__FE_COUTV__(eventDuration);
	bool   foundUnits = false;
	size_t i;
	for(i = 0; i < eventDuration.size(); ++i)
		if(eventDuration[i] == 's' || eventDuration[i] == 'm' ||
		   eventDuration[i] == 'u' || eventDuration[i] == 'n' || eventDuration[i] == 'c')
		{
			foundUnits = true;
			break;
		}

	if(!foundUnits)
	{
		__FE_SS__
		    << "No units were found in the input parameters 'Fixed-width Event Window "
		       "Duration' value: "
		    << eventDuration
		    << ". Please use units when specifying event window duration (s, ms, us, ns, "
		       "and clocks are allowed). For example '1.7us' or '1675ns' would be valid."
		    << __E__;
		__FE_SS_THROW__;
	}
	std::string eventDurationSplitNumber = eventDuration.substr(0, i);
	std::string eventDurationSplitUnits  = eventDuration.substr(i);
	__FE_COUTV__(eventDurationSplitNumber);
	__FE_COUTV__(eventDurationSplitUnits);

	//copied from CFO_Compiler.cpp::transcribeInstructions() [L494]
	uint64_t value;
	if(!StringMacros::getNumber(eventDurationSplitNumber, value))
	{
		__FE_SS__ << "The duration parameter value '" << eventDurationSplitNumber << " "
		          << eventDurationSplitUnits << "' is not a valid number. "
		          << "Use 0x### to indicate hex and b### to indicate binary; otherwise, "
		             "decimal is inferred."
		          << __E__;
		__FE_SS_THROW__;
	}
	//test floating point in case integer conversion dropped something
	double timeValue = strtod(eventDurationSplitNumber.c_str(), 0);
	__FE_COUTV__(timeValue);
	if(timeValue < value)
		timeValue = value;

	__FE_COUTV__(FPGAClock_);
	__FE_COUTV__(value);
	__FE_COUTV__(timeValue);

	uint32_t eventDurationInClocks;

	if(eventDurationSplitUnits == "s")  // Wait wanted in seconds
		eventDurationInClocks = timeValue * 1e9 / FPGAClock_;
	else if(eventDurationSplitUnits == "ms")  // Wait wanted in milliseconds
		eventDurationInClocks = timeValue * 1e6 / FPGAClock_;
	else if(eventDurationSplitUnits == "us")  // Wait wanted in microseconds
		eventDurationInClocks = timeValue * 1e3 / FPGAClock_;
	else if(eventDurationSplitUnits == "ns")  // Wait wanted in nanoseconds
	{
		if((value % FPGAClock_) != 0)
		{
			__FE_SS__ << "FPGA can only wait in multiples of " << FPGAClock_
			          << " ns: the input event duration value '" << value
			          << "' yields a remainder of " << (value % FPGAClock_) << __E__;
			__FE_SS_THROW__;
		}
		eventDurationInClocks = value / FPGAClock_;
	}
	else if(eventDurationSplitUnits == "clocks")  // Wait wanted in FPGA clocks
		eventDurationInClocks = value;
	else  //impossible
	{
		__FE_SS__ << "The event duration input parameter is missing a valid unit type "
		             "after parameter: "
		          << eventDurationSplitUnits
		          << ". Accepted unit types are clocks, ns, us, ms, and s." << __E__;
		__FE_SS_THROW__;
	}
	if(eventDurationInClocks < 40)
	{
		__FE_SS__ << "The event duration input parameter can not evaluate to less than "
		             "40 clocks (1000ns). The input value '"
		          << eventDurationSplitNumber << " " << eventDurationSplitUnits
		          << "' evaluates to " << eventDurationInClocks << "clocks < 40."
		          << __E__;
		__FE_SS_THROW__;
	}

	__FE_COUTV__(eventDurationInClocks);
	getDTC()->SetCFOEmulationEventWindowInterval(eventDurationInClocks);

	__FE_COUTV__(numberOfEventWindowMarkers);
	getDTC()->SetCFOEmulationNumHeartbeats(numberOfEventWindowMarkers);

	__FE_COUTV__(initialEventWindowTag);
	getDTC()->SetCFOEmulationTimestamp(DTCLib::DTC_EventWindowTag(initialEventWindowTag));

	__FE_COUTV__(eventWindowMode);
	getDTC()->SetCFOEmulationEventMode(eventWindowMode);

	__FE_COUTV__(enableClockMarkers);
	getDTC()->SetCFO40MHzClockMarkerEnable(DTCLib::DTC_Link_ID::DTC_Link_ALL,
	                                       enableClockMarkers);

	__FE_COUTV__(skipBy32);
	if(skipBy32)
		getDTC()->EnableDropDataToEmulateEventBuilding();
	else
		getDTC()->DisableDropDataToEmulateEventBuilding();

	__FE_COUTV__(enableAutogenDRP);
	if(enableAutogenDRP)
		getDTC()->EnableAutogenDRP();
	else
		getDTC()->DisableAutogenDRP();

	getDTC()->EnableReceiveCFOLink();  //enable forwarding if CFO timing link to ROCs

	// If the detached buffer-test thread is running, wait until it has finished
	// its ReleaseAllBuffers() before turning on CFO emulation — otherwise emulation
	// can start filling DMA buffers while the driver is still draining the old ones.
	if(bufferTestThreadStruct_ && bufferTestThreadStruct_->running_)
	{
		constexpr int kWaitMs    = 10;
		constexpr int kTimeoutMs = 7000;  // > release_all's 5s internal cap, with slack
		int           waited     = 0;
		while(!bufferTestThreadStruct_->releaseAllComplete_ && waited < kTimeoutMs)
		{
			std::this_thread::sleep_for(std::chrono::milliseconds(kWaitMs));
			waited += kWaitMs;
		}
		if(!bufferTestThreadStruct_->releaseAllComplete_)
		{
			__SS__ << "Timed out (" << kTimeoutMs
			       << " ms) waiting for buffer-test thread ReleaseAllBuffers to complete!"
			       << __E__;
			__SS_THROW__;
		}
		else
			__COUTT__ << "Buffer-test thread ReleaseAllBuffers complete after " << waited
			          << " ms; proceeding to enable CFO emulation." << __E__;
	}

	if(inEVBMode || (bufferTestThreadStruct_ && bufferTestThreadStruct_->running_ &&
	                 bufferTestThreadStruct_->inEVBMode_))
	{
		const auto readiness =
		    requireEVBBufferTestReady(getDTC(), evbOperatorIgnoreMask_);
		__FE_COUT_INFO__ << readiness;
	}

	__COUTT__ << "Enabling CFO Emulation!" << __E__;
	getDTC()->EnableCFOEmulation();

	// Record DTC Control (0x9100) as it is while the emulator runs, so the log shows
	// the live state rather than only the pre-start value.
	{
		std::stringstream ctrlSs;
		ctrlSs << "DTC Control (0x9100) after CFO emulator enable:\n"
		       << getDTC()->FormatDTCControl() << __E__;
		__FE_COUT_INFO__ << ctrlSs.str();
		outSs << ctrlSs.str();
	}

	outSs << "Launched CFO Emulator!" << __E__;
	return outSs.str();  //__SET_ARG_OUT__("Result", outSs.str());

}  //end SetCFOEmulatorFixedWidthEmulation()

//==============================================================================
void DTCFrontEndInterface::initDetachedBufferTest(
    uint64_t           initialEventWindowTag,
    bool               saveBinaryDataToFile,
    const std::string& saveBinaryDataFilename,
    bool               saveSubeventHeadersToDataFile,
    bool               doNotResetCounters,
    bool               skipBy32,
    uint32_t           packetThresholdToSave,
    bool               inEVBMode)
{
	__FE_COUTV__(saveBinaryDataToFile);
	__FE_COUTV__(doNotResetCounters);
	__FE_COUTV__(skipBy32);
	__FE_COUTV__(packetThresholdToSave);
	__FE_COUT__ << "Initializing detached buffer test!" << __E__;

	if(inEVBMode)
	{
		const auto readiness =
		    requireEVBBufferTestReady(getDTC(), evbOperatorIgnoreMask_);
		__FE_COUT_INFO__ << readiness;
	}

	if(!bufferTestThreadStruct_)  //initialize shared pointer for first time
		bufferTestThreadStruct_ =
		    std::make_shared<DTCFrontEndInterface::DetachedBufferTestThreadStruct>();

	requireNoMergeReaderOnThisDTC();

	if(bufferTestThreadStruct_->running_)
	{
		__FE_COUT__ << "Found buffer test thread already running... so re-initializing"
		            << __E__;

		// start mutex scope
		{
			std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
			bufferTestThreadStruct_->inSubeventMode_        = true;
			bufferTestThreadStruct_->inEVBMode_             = inEVBMode;
			bufferTestThreadStruct_->evbOperatorIgnoreMask_ = evbOperatorIgnoreMask_;
			bufferTestThreadStruct_->checkROCEmulatorData_  = checkROCEmulatorData_;
			bufferTestThreadStruct_->evbDrainOnly_          = evbDrainOnly_;
			bufferTestThreadStruct_->evbNumDestNodes_ =
			    inEVBMode ? getDTC()->ReadEVBNumberOfDestinationNodes() : 1;
			bufferTestThreadStruct_->activeMatch_ = false;
			bufferTestThreadStruct_->expectedEventTag_ =
			    initialEventWindowTag + (inEVBMode ? (getDTC()->ReadEVBLocalMACAddress() -
			                                          getDTC()->ReadEVBStartNode())
			                                       : 0);
			bufferTestThreadStruct_->saveBinaryData_         = saveBinaryDataToFile;
			bufferTestThreadStruct_->saveBinaryDataFilename_ = saveBinaryDataFilename;
			bufferTestThreadStruct_->saveSubeventHeadersToBinaryData_ =
			    saveSubeventHeadersToDataFile;
			bufferTestThreadStruct_->exitThread_         = false;
			bufferTestThreadStruct_->resetStartEventTag_ = true;
			bufferTestThreadStruct_->releaseAllComplete_ =
			    false;  // arm; thread will set true after its next ReleaseAllBuffers
			bufferTestThreadStruct_->doNotResetCounters_    = doNotResetCounters;
			bufferTestThreadStruct_->skipBy32_              = skipBy32;
			bufferTestThreadStruct_->packetThresholdToSave_ = packetThresholdToSave;
			bufferTestThreadStruct_->mergeMode_             = DetachedMergeMode::Off;
			bufferTestThreadStruct_->otherDTC_              = nullptr;
			bufferTestThreadStruct_->otherDTCUID_.clear();
		}
		__FE_COUT__ << "Found buffer test thread already running... so re-initializing "
		               "and reading data starting at event tag "
		            << initialEventWindowTag << " (0x" << std::hex
		            << initialEventWindowTag << ")" << __E__;
	}
	else
	{
		__FE_COUT__ << "Launching detached Buffer Test thread..." << __E__;
		// start mutex scope
		{
			std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
			bufferTestThreadStruct_->inSubeventMode_        = true;
			bufferTestThreadStruct_->inEVBMode_             = inEVBMode;
			bufferTestThreadStruct_->evbOperatorIgnoreMask_ = evbOperatorIgnoreMask_;
			bufferTestThreadStruct_->checkROCEmulatorData_  = checkROCEmulatorData_;
			bufferTestThreadStruct_->evbDrainOnly_          = evbDrainOnly_;
			bufferTestThreadStruct_->evbNumDestNodes_ =
			    inEVBMode ? getDTC()->ReadEVBNumberOfDestinationNodes() : 1;
			bufferTestThreadStruct_->activeMatch_ = false;
			bufferTestThreadStruct_->expectedEventTag_ =
			    initialEventWindowTag + (inEVBMode ? (getDTC()->ReadEVBLocalMACAddress() -
			                                          getDTC()->ReadEVBStartNode())
			                                       : 0);
			bufferTestThreadStruct_->saveBinaryData_         = saveBinaryDataToFile;
			bufferTestThreadStruct_->saveBinaryDataFilename_ = saveBinaryDataFilename;
			bufferTestThreadStruct_->saveSubeventHeadersToBinaryData_ =
			    saveSubeventHeadersToDataFile;
			bufferTestThreadStruct_->exitThread_         = false;
			bufferTestThreadStruct_->resetStartEventTag_ = false;
			bufferTestThreadStruct_->releaseAllComplete_ =
			    false;  // arm; thread will set true after its initial ReleaseAllBuffers
			bufferTestThreadStruct_->thisDTC_               = thisDTC_;
			bufferTestThreadStruct_->running_               = true;
			bufferTestThreadStruct_->error_                 = "";
			bufferTestThreadStruct_->doNotResetCounters_    = false;
			bufferTestThreadStruct_->skipBy32_              = skipBy32;
			bufferTestThreadStruct_->packetThresholdToSave_ = packetThresholdToSave;
			bufferTestThreadStruct_->mergeMode_             = DetachedMergeMode::Off;
			bufferTestThreadStruct_->otherDTC_              = nullptr;
			bufferTestThreadStruct_->otherDTCUID_.clear();
		}
		std::thread(
		    [](std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
		           threadStruct) {
			    DTCFrontEndInterface::detachedBufferTestThread(threadStruct);
		    },
		    bufferTestThreadStruct_)
		    .detach();
		__FE_COUT__ << "Launched detached Buffer Test thread and reading data DMA-0 "
		               "starting at event tag "
		            << initialEventWindowTag << " (0x" << std::hex
		            << initialEventWindowTag << ")" << __E__;
	}

	sleep(1);  //give time for buffer reading to be ready
}  //end initDetachedBufferTest()

//==============================================================================
uint64_t DTCFrontEndInterface::getDetachedBufferTestReceivedCount(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct)
{
	if(threadStruct->inEVBMode_)
		return threadStruct->subeventsCount_;
	else if(!threadStruct->inSubeventMode_)
		return threadStruct->eventsCount_;
	else
		return threadStruct->subeventsCount_;
}  //end getDetachedBufferTestReceivedCount()

//==============================================================================
std::string DTCFrontEndInterface::getDetachedBufferTestStatus(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct)
{
	//use mfSubject_ to label FE UID in GEN output macros
	std::string mfSubject_ = LOCAL_COUT_HDR;
	__GEN_COUT__ << "Get detached buffer test status..." << __E__;

	std::stringstream statusSs;

	// start mutex scope
	{
		std::lock_guard<std::mutex> lock(threadStruct->lock_);
		__GEN_COUT__ << "Have lock to read..." << __E__;

		if(threadStruct->error_ != "")
			statusSs << "Detached thread caught error:" << threadStruct->error_ << __E__;
		statusSs << "Detached thread running:"
		         << (threadStruct->running_ ? "true" : "false") << __E__;

		if(threadStruct->saveBinaryData_)
			statusSs << "Output file:"
			         << (std::string(__ENV__("OTSDAQ_DATA")) + "/" +
			             threadStruct->saveBinaryDataFilename_)
			         << __E__;

		statusSs << "Events count:" << threadStruct->eventsCount_ << __E__;
		statusSs << getDetachedMergeStatus(threadStruct, 0);
		statusSs << "Subevents count:" << threadStruct->subeventsCount_ << __E__;
		statusSs << "Subrun Transition count:" << threadStruct->subrunTransitionCount_
		         << __E__;

		if(threadStruct->saveBinaryData_ && threadStruct->packetThresholdToSave_ > 0)
			statusSs << "Saved " << (threadStruct->inSubeventMode_ ? "subevent" : "event")
			         << " count:" << threadStruct->savedCount_
			         << " (data packet threshold = "
			         << threadStruct->packetThresholdToSave_ << ")" << __E__;

		statusSs << "Total Subevent Bytes Transferred (including Headers): "
		         << threadStruct->totalSubeventBytesTransferred_ << __E__;

		long long ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(
		        threadStruct->transferEndTime_ - threadStruct->transferStartTime_)
		        .count();
		if(ns > 1000)  //prevent divide by 0
		{
			statusSs << "Data Transfer Duration: " << ns / 1000.0 / 1000.0 << " ms"
			         << __E__;
			statusSs << "Average Data Rate: "
			         << ((double)threadStruct->totalSubeventBytesTransferred_) /
			                (ns / 1000.0)
			         << " MB/s" << __E__;
		}
		else
			statusSs << "Data Transfer Duration too short to establish date rate."
			         << __E__;

		statusSs << "Starting Event Window Tag:" << threadStruct->expectedEventTag_
		         << __E__;
		statusSs << "Next Expected Event Window Tag:" << threadStruct->nextEventWindowTag_
		         << __E__;
		if(ns > 1000)  //prevent divide by 0
		{
			statusSs << "Average Event Rate: "
			         << (long long)((threadStruct->nextEventWindowTag_ -
			                         threadStruct->expectedEventTag_) /
			                        (ns / 1000.0 / 1000.0 / 1000.0))
			         << " Events/s" << __E__;
		}
		statusSs << "Mismatched Event Tags count:"
		         << threadStruct->mismatchedEventTagsCount_ << __E__;

		if(threadStruct->mismatchedEventTagJumps_.size() < 20)
		{
			statusSs << "\t Mismatched Tag Jumps..." << __E__;
			for(size_t i = 0; i < threadStruct->mismatchedEventTagJumps_.size(); ++i)
				statusSs << "\t\t Mismatch Jump-" << i << " Expected:"
				         << threadStruct->mismatchedEventTagJumps_[i].first << std::hex
				         << "(0x" << threadStruct->mismatchedEventTagJumps_[i].first
				         << ")" << std::dec << " Received:"
				         << threadStruct->mismatchedEventTagJumps_[i].second << std::hex
				         << "(0x" << threadStruct->mismatchedEventTagJumps_[i].second
				         << ")" << std::dec << __E__;
		}
		else
		{
			statusSs << "\t TOO MANY Mismatched Tag Jumps (showing 10)..." << __E__;
			for(size_t i = 0; i < 10; ++i)
				statusSs << "\t\t Mismatch Jump-" << i << " Expected:"
				         << threadStruct->mismatchedEventTagJumps_[i].first << std::hex
				         << "(0x" << threadStruct->mismatchedEventTagJumps_[i].first
				         << ")" << std::dec << " Received:"
				         << threadStruct->mismatchedEventTagJumps_[i].second << std::hex
				         << "(0x" << threadStruct->mismatchedEventTagJumps_[i].second
				         << ")" << std::dec << __E__;
		}

		statusSs << "ROC Fragments..." << __E__;
		for(size_t i = 0; i < threadStruct->rocFragmentsCount_.size(); ++i)
			statusSs << "\t Roc-" << i
			         << " Fragments count:" << threadStruct->rocFragmentsCount_[i]
			         << __E__;

		statusSs << "ROC Payload Empty count..." << __E__;
		for(size_t i = 0; i < threadStruct->rocPayloadEmptyCount_.size(); ++i)
			statusSs << "\t Roc-" << i
			         << " Payload Empty count:" << threadStruct->rocPayloadEmptyCount_[i]
			         << __E__;

		statusSs << "ROC Payload Byte count..." << __E__;
		for(size_t i = 0; i < threadStruct->rocPayloadByteCount_.size(); ++i)
			statusSs << "\t Roc-" << i
			         << " Payload bytes:" << threadStruct->rocPayloadByteCount_[i]
			         << __E__;

		statusSs << "ROC Subevent Header Timeouts..." << __E__;
		for(size_t i = 0; i < threadStruct->rocFragmentTimeoutsCount_.size(); ++i)
			statusSs << "\t Roc-" << i << " Subevent Timeouts count:"
			         << threadStruct->rocFragmentTimeoutsCount_[i] << __E__;

		statusSs << "ROC Fragment Header Timeouts..." << __E__;
		for(size_t i = 0; i < threadStruct->rocHeaderTimeoutsCount_.size(); ++i)
			statusSs << "\t Roc-" << i << " Fragment Header Timeouts count:"
			         << threadStruct->rocHeaderTimeoutsCount_[i] << __E__;

		size_t totalROCerrors = 0;
		statusSs << "ROC Errors (Timeouts + others)..." << __E__;
		for(size_t i = 0; i < threadStruct->rocFragmentErrorsCount_.size(); ++i)
		{
			statusSs << "\t Roc-" << i << " Fragment Errors count:"
			         << threadStruct->rocFragmentErrorsCount_[i] << __E__;
			totalROCerrors += threadStruct->rocFragmentErrorsCount_[i];
		}

		if(threadStruct->checkROCEmulatorData_)
		{
			statusSs << "ROC Emulator Data Check (16-bit pairs [constant, counter+2], "
			            "continuous per "
			            "source and link; equal packet count on every block)..."
			         << __E__;
			statusSs << "\t Expected packets per block: "
			         << threadStruct->rocEmulatorExpectedPackets_ << __E__;
			for(size_t i = 0; i < threadStruct->rocEmulatorDataErrorsCount_.size(); ++i)
			{
				statusSs << "\t Roc-" << i << " Pattern errors:"
				         << threadStruct->rocEmulatorDataErrorsCount_[i]
				         << " Packet-count errors:"
				         << threadStruct->rocEmulatorPacketCountErrorsCount_[i] << __E__;
				totalROCerrors += threadStruct->rocEmulatorDataErrorsCount_[i] +
				                  threadStruct->rocEmulatorPacketCountErrorsCount_[i];
			}
			for(const auto& firstError : threadStruct->rocEmulatorFirstErrors_)
				statusSs << "\t\t " << firstError << __E__;
		}
		else
			statusSs << "ROC Emulator Data Check: off" << __E__;

		if(threadStruct->error_ != "" || totalROCerrors)
		{
			__SS__ << "Error identified in the detached buffer status";
			if(totalROCerrors)
				ss << ". Check the ROC Errors (Timeouts + others) section for details: ";
			else
				ss << ": ";
			__COUT_ERR__ << ss.str();
			ss << "\n" << statusSs.str();
			return ss.str();
		}
	}
	__GEN_COUT__ << "Done getting detached buffer test status..." << __E__;

	return statusSs.str();
}  //end getDetachedBufferTestStatus()

//==============================================================================
std::string DTCFrontEndInterface::getDetachedBufferTestEVBStatus(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct)
{
	std::string mfSubject_ = LOCAL_COUT_HDR;
	__GEN_COUT__ << "Get detached buffer test EVB status..." << __E__;

	std::stringstream statusSs;

	// pad label so all values start in the same column
	const int kvW = 48;
	auto      kv  = [&statusSs, kvW](const std::string& label) -> std::stringstream& {
		statusSs << std::left << std::setw(kvW) << (label + ":") << std::right;
		return statusSs;
	};

	{
		std::lock_guard<std::mutex> lock(threadStruct->lock_);

		if(threadStruct->error_ != "")
			kv("Detached thread caught error") << threadStruct->error_ << __E__;
		kv("Detached thread running")
		    << (threadStruct->running_ ? "true" : "false") << __E__;
		kv("Mode") << (threadStruct->evbDrainOnly_ ? "EVB DRAIN-ONLY (no event assembly)"
		                                           : "EVB")
		           << __E__;
		if(threadStruct->evbDrainOnly_)
		{
			kv("EVB Drain-Only Chunk Bytes Seen (DTC cumulative)")
			    << (threadStruct->thisDTC_ ? threadStruct->thisDTC_->GetEVBDrainedBytes()
			                               : 0)
			    << __E__;
			kv("EVB DMA Buffers Read (DTC cumulative)")
			    << (threadStruct->thisDTC_
			            ? threadStruct->thisDTC_->GetEVBDMABuffersRead()
			            : 0)
			    << __E__;
			kv("EVB Event Tags Seen (DTC cumulative)")
			    << (threadStruct->thisDTC_
			            ? threadStruct->thisDTC_->FormatEVBEventTagsSeen()
			            : std::string("no DTC"))
			    << __E__;
			statusSs << "\tDrain-only: SubEvents/Event counts stay 0 by design; Total "
			            "Subevent Bytes and "
			            "Average Data Rate below are FAFA chunk payload bytes (subevent "
			            "data incl. headers, "
			            "without the 8-byte chunk headers).  Compare the MB/s against a "
			            "normal EVB run at the "
			            "same settings to size the software assembly cost."
			         << __E__;
		}
		statusSs << getDetachedMergeStatus(threadStruct, kvW);

		if(threadStruct->saveBinaryData_)
			kv("Output file") << (std::string(__ENV__("OTSDAQ_DATA")) + "/" +
			                      threadStruct->saveBinaryDataFilename_)
			                  << __E__;

		kv("SubEvents count") << threadStruct->subeventsCount_ << __E__;
		kv("Subrun Transition count") << threadStruct->subrunTransitionCount_ << __E__;
		kv("Total Subevent Bytes (incl. Headers)")
		    << threadStruct->totalSubeventBytesTransferred_ << __E__;

		long long ns =
		    std::chrono::duration_cast<std::chrono::nanoseconds>(
		        threadStruct->transferEndTime_ - threadStruct->transferStartTime_)
		        .count();
		if(ns > 1000)
		{
			kv("Data Transfer Duration") << ns / 1000.0 / 1000.0 << " ms" << __E__;
			kv("Average Data Rate")
			    << ((double)threadStruct->totalSubeventBytesTransferred_) / (ns / 1000.0)
			    << " MB/s" << __E__;
			uint64_t eventsReleased = threadStruct->thisDTC_->GetEVBEventsReleased();
			double   durationSec    = ns / 1000.0 / 1000.0 / 1000.0;
			uint8_t  numDest        = threadStruct->thisDTC_->GetEVBNumSources();
			double   evtRate        = eventsReleased / durationSec;
			double   fullRate       = eventsReleased * numDest / durationSec;
			kv("Average Event Rate")
			    << std::fixed << std::setprecision(1)
			    << (evtRate >= 1000.0 ? evtRate / 1000.0 : evtRate)
			    << (evtRate >= 1000.0 ? " kEvents/s" : " Events/s") << __E__;
			kv("Extrapolated Full EVB Event Rate")
			    << std::fixed << std::setprecision(1)
			    << (fullRate >= 1000.0 ? fullRate / 1000.0 : fullRate)
			    << (fullRate >= 1000.0 ? " kEvents/s" : " Events/s") << " (x"
			    << (int)numDest << " nodes)" << __E__;
		}
		else
			statusSs << "Data Transfer Duration too short to establish data rate."
			         << __E__;

		kv("Starting Event Window Tag") << threadStruct->expectedEventTag_ << __E__;
		kv("Next Expected Event Window Tag")
		    << threadStruct->nextEventWindowTag_ << __E__;
		kv("Mismatched Event Tags count")
		    << threadStruct->mismatchedEventTagsCount_ << __E__;
		if(threadStruct->mismatchedEventTagJumps_.size() > 0)
		{
			size_t nShow = threadStruct->mismatchedEventTagJumps_.size();
			if(nShow > 20)
			{
				statusSs << "\t TOO MANY Mismatched Tag Jumps (showing 20 of " << nShow
				         << ")..." << __E__;
				nShow = 20;
			}
			else
				statusSs << "\t Mismatched Tag Jumps (Expected -> Received)..." << __E__;
			for(size_t i = 0; i < nShow; ++i)
				statusSs << "\t\t Jump-" << i << " Expected:"
				         << threadStruct->mismatchedEventTagJumps_[i].first
				         << " Received:"
				         << threadStruct->mismatchedEventTagJumps_[i].second << __E__;
		}

		kv("EVB FAFA Chunks Parsed (DTC cumulative)")
		    << (threadStruct->thisDTC_ ? threadStruct->thisDTC_->GetEVBChunksParsed() : 0)
		    << __E__;
		kv("EVB Remote FAFA Chunk Sizes (DTC cumulative)")
		    << (threadStruct->thisDTC_
		            ? threadStruct->thisDTC_->FormatEVBRemoteChunkSizes()
		            : std::string("n/a"))
		    << __E__;
		kv("EVB Framing Errors (DTC cumulative)")
		    << (threadStruct->thisDTC_ ? threadStruct->thisDTC_->GetEVBFramingErrors()
		                               : 0)
		    << __E__;
		kv("EVB Split Subevents Joined (DTC cumulative)")
		    << (threadStruct->thisDTC_
		            ? threadStruct->thisDTC_->GetEVBSplitSubeventsJoined()
		            : 0)
		    << __E__;
		{
			// Software time profile: where the host thread spent its time per loop iteration,
			// then the per-step split inside GetEVBDataAsEvents (DTCLib).  Compare against the
			// drain-only run: everything in Step 4/5 and in event handling is the assembly cost.
			const uint64_t readerNs   = threadStruct->evbLoopReaderNs_.load();
			const uint64_t pollNs     = threadStruct->evbLoopStatusPollNs_.load();
			const uint64_t handlingNs = threadStruct->evbLoopHandlingNs_.load();
			const uint64_t loopNs     = readerNs + pollNs + handlingNs;
			const uint64_t iterations = threadStruct->evbLoopIterations_.load();
			statusSs << "Software EVB loop time profile (" << iterations
			         << " iterations, " << std::fixed << std::setprecision(1)
			         << loopNs / 1e6 << " ms in loop)..." << __E__;
			auto loopRow = [&statusSs, loopNs, iterations](const char* label,
			                                               uint64_t    ns) {
				statusSs << "\t " << std::left << std::setw(36) << label << std::right
				         << std::setw(10) << std::fixed << std::setprecision(1)
				         << ns / 1e6 << " ms " << std::setw(6) << std::setprecision(1)
				         << (loopNs ? 100.0 * ns / loopNs : 0.0) << " %"
				         << "   " << std::setw(8) << std::setprecision(2)
				         << (iterations ? ns / 1e3 / iterations : 0.0) << " us/iteration"
				         << __E__;
			};
			loopRow("GetEVBDataAsEvents (DTCLib)", readerNs);
			loopRow("0x9370 poll + checks + snapshots", pollNs);
			loopRow("event handling (merge + handle)", handlingNs);
			statusSs << "\t Inside GetEVBDataAsEvents (DTC cumulative): "
			         << (threadStruct->thisDTC_
			                 ? threadStruct->thisDTC_->FormatEVBReadProfile()
			                 : std::string("n/a\n"));
		}
		const bool mergingStatus =
		    threadStruct->mergeMode_ != DetachedMergeMode::Off && threadStruct->otherDTC_;
		if(threadStruct->thisDTC_)
		{
			kv(mergingStatus ? "EVB Complete Events Released (DTC_0 half)"
			                 : "EVB Complete Events Released (DTC cumulative)")
			    << threadStruct->thisDTC_->GetEVBEventsReleased()
			    << " (N=" << (int)threadStruct->thisDTC_->GetEVBNumSources()
			    << " subevents each)" << __E__;
			kv("EVB Open Tags awaiting completion")
			    << threadStruct->thisDTC_->GetEVBOpenTagCount() << " (timeout "
			    << threadStruct->thisDTC_->GetEVBEventTimeout().count() << " ms)"
			    << __E__;
		}
		if(mergingStatus)
		{
			kv("DTC_1 EVB Complete Events Released (DTC_1 half)")
			    << threadStruct->otherDTC_->GetEVBEventsReleased()
			    << " (N=" << (int)threadStruct->otherDTC_->GetEVBNumSources()
			    << " subevents each)" << __E__;
			kv("DTC_1 EVB Open Tags awaiting completion")
			    << threadStruct->otherDTC_->GetEVBOpenTagCount() << __E__;
		}

		if(!threadStruct->evbRocFragmentsBySource_.empty())
		{
			// EVB mode: one subevent per source DTC per event, so report per source
			statusSs
			    << "ROC Fragments per source DTC (one subevent per source per event)..."
			    << __E__;
			for(auto& [src, v] : threadStruct->evbRocFragmentsBySource_)
			{
				statusSs << "\t Source 0x" << std::hex << static_cast<int>(src & 0xFF)
				         << std::dec << ((src >> 8) ? " via DTC_1" : "") << ":";
				for(size_t i = 0; i < v.size(); ++i)
					statusSs << "  Roc-" << i << "=" << v[i];
				statusSs << __E__;
			}
			statusSs << "ROC Payload bytes per source DTC..." << __E__;
			for(auto& [src, v] : threadStruct->evbRocPayloadBytesBySource_)
			{
				statusSs << "\t Source 0x" << std::hex << static_cast<int>(src & 0xFF)
				         << std::dec << ((src >> 8) ? " via DTC_1" : "") << ":";
				for(size_t i = 0; i < v.size(); ++i)
					statusSs << "  Roc-" << i << "=" << v[i];
				statusSs << __E__;
			}
		}
		else
		{
			statusSs << "ROC Fragments..." << __E__;
			for(size_t i = 0; i < threadStruct->rocFragmentsCount_.size(); ++i)
				statusSs << "\t Roc-" << i
				         << " Fragments count:" << threadStruct->rocFragmentsCount_[i]
				         << __E__;

			statusSs << "ROC Payload Byte count..." << __E__;
			for(size_t i = 0; i < threadStruct->rocPayloadByteCount_.size(); ++i)
				statusSs << "\t Roc-" << i
				         << " Payload bytes:" << threadStruct->rocPayloadByteCount_[i]
				         << __E__;
		}

		try
		{
			statusSs << "HW EVB Counters..." << __E__;
			const int hwW = 18;
			auto hw = [&statusSs, hwW](const std::string& label) -> std::stringstream& {
				statusSs << "\t " << std::left << std::setw(hwW) << (label + ":")
				         << std::right;
				return statusSs;
			};
			// read each counter once so the printed values and the check agree
			uint16_t rocIn    = threadStruct->thisDTC_->ReadEVBROCInputWords();
			uint16_t selfXfer = threadStruct->thisDTC_->ReadEVBSelfTransferWords();
			uint16_t ddrFifo  = threadStruct->thisDTC_->ReadEVBDDRFIFOWriteWords();
			uint16_t ddrToTx  = threadStruct->thisDTC_->ReadEVBDDRToTXWords();
			uint16_t gbeRx    = threadStruct->thisDTC_->ReadEVBGBERXWords();
			uint16_t bufmgr   = threadStruct->thisDTC_->ReadEVBBufferManagerOutputWords();
			uint16_t output   = threadStruct->thisDTC_->ReadEVBDMAOutputWords();
			if(rocIn || gbeRx || threadStruct->subeventsCount_)
				threadStruct->evbTrafficStarted_ = true;
			hw("wc_roc_input") << rocIn << __E__;
			hw("wc_self_transfer") << selfXfer << __E__;
			hw("wc_gbe_ddr_fifo") << ddrFifo << __E__;
			hw("wc_ddr_to_tx") << ddrToTx << __E__;
			hw("wc_gbe_rx") << gbeRx << __E__;
			hw("wc_bufmgr_output") << bufmgr << __E__;
			hw("wc_output_stream") << output << __E__;
			// counters are 16-bit and wrap, so the sum must be compared mod 2^16
			statusSs << "\t Zero-sum check (roc_input == (self + ddr_fifo) mod 65536): "
			         << (rocIn == static_cast<uint16_t>(selfXfer + ddrFifo) ? "PASS"
			                                                                : "MISMATCH")
			         << __E__;
			statusSs << "\t Zero-sum check (ddr_fifo == ddr_to_tx): "
			         << (ddrFifo == ddrToTx ? "PASS" : "MISMATCH") << __E__;
			uint16_t expected = static_cast<uint16_t>(selfXfer + bufmgr);
			statusSs << "\t Zero-sum check (output == (self + bufmgr) mod 65536): "
			         << (output == expected ? "PASS" : "MISMATCH") << " <= " << output
			         << " == (" << selfXfer << " + " << bufmgr
			         << ") mod 65536 = " << expected << __E__;
			{
				if(threadStruct->evbStallAtStartValid_)
				{
					std::vector<uint32_t> stallAtEnd;
					if(threadStruct->evbStallAtEndValid_)
						for(const auto& value : threadStruct->evbStallAtEnd_)
							stallAtEnd.push_back(value);
					else  // run still going: up to now
						stallAtEnd = threadStruct->thisDTC_->ReadEVBStallCounters();
					// evbStallAtStart_ is the LAST snapshot (it moves every ~8 s while the
					// accumulated sum takes the earlier spans), so the tail is end - last snapshot
					std::vector<uint64_t> totals;
					for(size_t index = 0; index < threadStruct->evbStallAtStart_.size() &&
					                      index < stallAtEnd.size();
					    ++index)
						totals.push_back(
						    threadStruct->evbStallAccumulated_[index] +
						    static_cast<uint32_t>(stallAtEnd[index] -
						                          threadStruct->evbStallAtStart_[index]));
					statusSs << "HW EVB Stall Time over the run (first subevent -> "
					         << (threadStruct->evbStallAtEndValid_ ? "last subevent"
					                                               : "now")
					         << ")..." << __E__
					         << threadStruct->thisDTC_->FormatEVBStallCountersTotalsText(
					                totals, "\t ");
				}
				else
					statusSs << "HW EVB Stall Time (0x9210-0x9228, since SoftReset; no "
					            "run snapshot)..."
					         << __E__
					         << threadStruct->thisDTC_->FormatEVBStallCountersText("\t ");
			}
			{
				// one line per snapshot; entry i is for the source DTC with EVB address (start node + i)
				std::lock_guard<std::mutex> offsetRowLock(
				    threadStruct->evbOffsetRowLock_);
				statusSs << "EVB Offset Row during the run (stats type 0x6 via 0x9160, "
				            "signed clocks, every 5 s while data flows): "
				         << threadStruct->evbOffsetRowSnapshots_.size() << " snapshot(s)"
				         << __E__;
				for(const auto& offsetRowSnapshot : threadStruct->evbOffsetRowSnapshots_)
				{
					statusSs << "\t OffsetRow at " << std::fixed << std::setprecision(1)
					         << offsetRowSnapshot.first << " s:";
					statusSs.unsetf(std::ios_base::floatfield);
					for(const auto& offsetRowValue : offsetRowSnapshot.second)
						statusSs << " " << offsetRowValue;
					statusSs << __E__;
				}
			}
		}
		catch(const std::exception& e)
		{
			statusSs << "HW EVB Counters: read error: " << e.what() << __E__;
		}

		bool resendStillPending = false;
		try
		{
			const uint32_t evbErr = readEVBBufferTestStatus(threadStruct->thisDTC_);
			const auto     check =
			    DTCLib::CheckEVBStatus(evbErr & ~threadStruct->evbStickyIgnoreMask_,
			                           threadStruct->evbTrafficStarted_,
			                           threadStruct->evbNumDestNodes_ > 1);
			threadStruct->evbStickyErrorsSeen_.fetch_or(check.stickyErrors);
			statusSs << "HW EVB Status..." << __E__
			         << DTCLib::FormatEVBStatusCheck(
			                evbErr,
			                threadStruct->thisDTC_->getDeviceUID(),
			                threadStruct->evbTrafficStarted_,
			                threadStruct->evbNumDestNodes_ > 1,
			                false /* keep GUI descriptions plain-language */,
			                threadStruct->evbStickyIgnoreMask_);
			if(evbHasRetransmission(threadStruct->thisDTC_))
			{
				unsigned peersRequestingResend = 0;
				statusSs << "HW EVB Retransmission..." << __E__
				         << formatEVBRetransmission(
				                threadStruct->thisDTC_, "\t ", peersRequestingResend);
				resendStillPending = !threadStruct->running_ &&
				                     (check.resendActive || peersRequestingResend > 0);
			}
		}
		catch(const std::exception& e)
		{
			threadStruct->evbStatusReadFailed_ = true;
			statusSs << "HW EVB Status: read error: " << e.what() << __E__;
		}
		if(mergingStatus)
		{
			try
			{
				const uint32_t evbErr1 = readEVBBufferTestStatus(threadStruct->otherDTC_);
				statusSs << "HW EVB Status (DTC_1, " << threadStruct->otherDTCUID_
				         << ")..." << __E__
				         << DTCLib::FormatEVBStatusCheck(
				                evbErr1,
				                threadStruct->otherDTC_->getDeviceUID(),
				                threadStruct->evbTrafficStarted_,
				                threadStruct->evbNumDestNodesOther_ > 1,
				                false /* keep GUI descriptions plain-language */,
				                evbKnownDefectMask(threadStruct->otherDTC_) |
				                    evbRecoveredLossMask(threadStruct->otherDTC_));
			}
			catch(const std::exception& e)
			{
				statusSs << "HW EVB Status (DTC_1): read error: " << e.what() << __E__;
			}
		}
		{
			// bit 17 = self-throttle: this DTC is >1024 tags ahead of its slowest peer.  A run
			// that ends with open tags at the cap and a high bit-17 fraction stopped on the
			// throttle (peer behind), not on a fault (hw agent 2026-09-24).
			const uint64_t polls = threadStruct->evbStatusPolls_.load();
			const uint64_t st    = threadStruct->evbSelfThrottlePolls_.load();
			kv("HW EVB self-throttle (bit 17) polls") << st << " of " << polls;
			if(polls)
				statusSs << " (" << std::fixed << std::setprecision(1)
				         << (100.0 * st / polls) << "%)";
			statusSs << __E__;
			// bit 23 = PCIe DMA back-pressure: the sink (this reader) was not keeping up at the
			// poll; the direct test of whether software is the bottleneck (hw agent 2026-10-07)
			const uint64_t dmaBackpressure =
			    threadStruct->evbDMABackpressurePolls_.load();
			kv("HW EVB DMA back-pressure (bit 23) polls")
			    << dmaBackpressure << " of " << polls;
			if(polls)
				statusSs << " (" << std::fixed << std::setprecision(1)
				         << (100.0 * dmaBackpressure / polls) << "%)";
			statusSs << __E__;
			// bit 18 = this DTC's window has data but the destination gave no credit; bit 22 =
			// a peer's data is piling up in this DTC's RX source buffer (hw agent 2026-10-07)
			const uint64_t creditThrottle = threadStruct->evbCreditThrottlePolls_.load();
			kv("HW EVB credit throttle (bit 18) polls")
			    << creditThrottle << " of " << polls;
			if(polls)
				statusSs << " (" << std::fixed << std::setprecision(1)
				         << (100.0 * creditThrottle / polls) << "%)";
			statusSs << __E__;
			const uint64_t rxBufferHigh = threadStruct->evbRxBufferHighPolls_.load();
			kv("HW EVB RX buffer high (bit 22) polls") << rxBufferHigh << " of " << polls;
			if(polls)
				statusSs << " (" << std::fixed << std::setprecision(1)
				         << (100.0 * rxBufferHigh / polls) << "%)";
			statusSs << __E__;
			// all live bits in one row, so bits 19/20/21 are visible without a code change each time
			kv("HW EVB live bits 16..23 poll shares");
			for(unsigned int liveBit = 16; liveBit < 24; ++liveBit)
			{
				const uint64_t bitPolls =
				    threadStruct->evbLiveBitPolls_[liveBit - 16].load();
				statusSs << (liveBit == 16 ? "" : "  ") << "b" << liveBit << "="
				         << std::fixed << std::setprecision(1)
				         << (polls ? 100.0 * bitPolls / polls : 0.0) << "%";
			}
			statusSs << "  (16 ROC held, 17 self-throttle, 18 credit, 19 DDR almost "
			            "full, 20, 21, "
			            "22 RX buffer high, 23 DMA back-pressure)"
			         << __E__;
		}
		try
		{
			// hw agent 2026-11-09: the 0x9264 counts per DTC in the run summary; the layout
			// depends on the bitfile of this DTC.  refused_whole_frames is normal recovery
			// and is not part of the run validity.
			const uint32_t rxBadEnd   = threadStruct->thisDTC_->ReadEVBRxBadEndRaw();
			const uint32_t designDate = threadStruct->thisDTC_->ReadDesignDateRaw();
			kv("HW EVB RX frame ends (0x9264)")
			    << "0x" << std::hex << std::setw(8) << std::setfill('0') << rxBadEnd
			    << std::dec << std::setfill(' ') << "  "
			    << DTCLib::DTC_Registers::FormatEVBRxBadEndText(
			           DTCLib::DTC_Registers::DecodeEVBRxBadEnd(rxBadEnd, designDate))
			    << __E__;
		}
		catch(const std::exception& e)
		{
			kv("HW EVB RX frame ends (0x9264)") << "read error: " << e.what() << __E__;
		}
		try
		{
			// hw agent 2026-11-19: 0x927C [31:24] = rewinds refused by this sender's DDR ring
			// since SoftReset; must be 0 (stops at 0xff)
			const uint32_t latestRewindRefusal =
			    threadStruct->thisDTC_->ReadEVBLatestRewindRefusalRaw();
			const unsigned rewindsRefused =
			    DTCLib::DTC_Registers::EVBRewindsRefusedCount(latestRewindRefusal);
			kv("HW EVB rewinds refused (0x927C[31:24])")
			    << rewindsRefused << (rewindsRefused ? "  (must be 0)" : "") << "  raw 0x"
			    << std::hex << std::setw(8) << std::setfill('0') << latestRewindRefusal
			    << std::dec << std::setfill(' ') << "  ring acknowledged index "
			    << (latestRewindRefusal & 0xFFFFFu) << __E__;
		}
		catch(const std::exception& e)
		{
			kv("HW EVB rewinds refused (0x927C[31:24])")
			    << "read error: " << e.what() << __E__;
		}
		if(threadStruct->evbFirstStickyValid_)
		{
			const int64_t afterUs = threadStruct->evbFirstStickyAfterTrafficUs_.load();
			kv("HW EVB first sticky latch")
			    << "0x" << std::hex << std::setw(4) << std::setfill('0')
			    << threadStruct->evbFirstStickyMask_.load() << std::dec
			    << std::setfill(' ')
			    << (afterUs >= 0 ? " at " + std::to_string(afterUs / 1000.0) +
			                           " ms after traffic start"
			                     : std::string(" before traffic was seen"))
			    << ", iteration #" << threadStruct->evbFirstStickyIteration_.load()
			    << ", SubEvents so far " << threadStruct->evbFirstStickySubevents_.load()
			    << __E__;
		}
		else
			kv("HW EVB first sticky latch") << "none during this run" << __E__;
		if(threadStruct->evbBit12SnapshotValid_)
		{
			const uint32_t snapshot = threadStruct->evbBit12Snapshot_.load();
			const int64_t  afterUs  = threadStruct->evbBit12AfterTrafficUs_.load();
			kv("HW EVB 0x9370 at first bit 12 poll")
			    << "0x" << std::hex << std::setw(8) << std::setfill('0') << snapshot
			    << std::dec << std::setfill(' ') << "  bit 9 " << ((snapshot >> 9) & 1u)
			    << ", bit 10 " << ((snapshot >> 10) & 1u) << ", bit 11 "
			    << ((snapshot >> 11) & 1u)
			    << (afterUs >= 0 ? " at " + std::to_string(afterUs / 1000.0) +
			                           " ms after traffic start"
			                     : std::string(""))
			    << " (bits 10/11 clear here = this DTC's own TX was clean when its RX "
			       "caught a bad "
			       "beat count; other DTCs: see the post-run EVB Status)"
			    << __E__;
		}
		if(threadStruct->evbStickyErrorsSeen_)
			kv("HW EVB run validity")
			    << "INVALID: sticky errors observed during this test: 0x" << std::hex
			    << threadStruct->evbStickyErrorsSeen_.load() << std::dec << __E__;
		else if(resendStillPending)
			kv("HW EVB run validity") << "INVALID: a resend is still pending after the "
			                             "test stopped (bit 27 or a "
			                             "peer's resend_req set); if traffic was still "
			                             "flowing, re-check with EVB "
			                             "Status once quiet"
			                          << __E__;
		else if(threadStruct->evbStatusReadFailed_)
			kv("HW EVB run validity")
			    << "UNKNOWN: a hardware status check failed" << __E__;
		else
			kv("HW EVB run validity")
			    << "No defined sticky errors observed; verify end-of-run word parity"
			    << __E__;
		statusSs << "Parity is authoritative only after traffic stops and DMA drains, "
		            "with all DTCs "
		            "SoftReset together before the first event; compare mod 65536."
		         << __E__;

		if(threadStruct->error_ != "" || threadStruct->evbFramingErrors_ > 0 ||
		   threadStruct->evbStickyErrorsSeen_ || threadStruct->evbStatusReadFailed_ ||
		   resendStillPending)
		{
			__SS__ << "Error identified in the detached buffer EVB status";
			if(threadStruct->evbFramingErrors_ > 0)
				ss << ". Framing errors: " << threadStruct->evbFramingErrors_;
			ss << ": ";
			__COUT_ERR__ << ss.str();
			ss << "\n" << statusSs.str();
			return ss.str();
		}
	}
	__GEN_COUT__ << "Done getting detached buffer test EVB status..." << __E__;

	return statusSs.str();
}  //end getDetachedBufferTestEVBStatus()

//==============================================================================
void DTCFrontEndInterface::handleDetachedSubevent(
    const DTCLib::DTC_SubEvent&                                           subeventIn,
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct,
    uint64_t                                                              tagOffset,
    uint8_t                                                               sourceGroup)
{
	//use mfSubject_ to label FE UID in GEN output macros
	std::string mfSubject_ = LOCAL_COUT_HDR;

	const DTCLib::DTC_SubEvent* subevent = &subeventIn;

	++(threadStruct->subeventsCount_);

#if 1
	// check the subevent tag window
	//
	// EVB mode: every tag destined for this DTC arrives N times, once from each of the
	// N source DTCs (one local, N-1 remote), in no fixed order.  Accept tag T from each
	// distinct source once; only after all N sources have delivered T does the expected
	// tag advance by N.  A repeat from a source already seen for T, or any other tag, is
	// a mismatch.
	const uint64_t rxTag = subevent->GetEventWindowTag().GetEventWindowTag(true);
	// Merge modes track the pair's base tag (== DTC_0's tag); a DTC_1 subevent in
	// even/odd mode carries base+1, so the caller passes tagOffset=1 for it.
	const uint64_t effTag  = rxTag - tagOffset;
	const bool     merging = threadStruct->mergeMode_ != DetachedMergeMode::Off;
	// EVB mode: N = number of source DTCs per tag.  Use the DTC's live value (refreshed by
	// GetEVBDataAsEvents from register 0x9158 on every data buffer) rather than the value
	// cached at thread init, which may predate 'EVB Init' programming that register.
	const uint8_t evbN = (threadStruct->inEVBMode_ && threadStruct->thisDTC_ &&
	                      threadStruct->thisDTC_->GetEVBNumSources() > 0)
	                         ? threadStruct->thisDTC_->GetEVBNumSources()
	                         : threadStruct->evbNumDestNodes_;
	const uint8_t evbNOther =
	    (threadStruct->inEVBMode_ && merging && threadStruct->otherDTC_ &&
	     threadStruct->otherDTC_->GetEVBNumSources() > 0)
	        ? threadStruct->otherDTC_->GetEVBNumSources()
	        : threadStruct->evbNumDestNodesOther_;
	// subevents expected per (merged) event before the expected tag advances, and the
	// stride between DTC_0's consecutive base tags
	const size_t expectedSources = threadStruct->inEVBMode_
	                                   ? size_t(evbN) + (merging ? size_t(evbNOther) : 0)
	                                   : (merging ? 2 : 1);
	const uint64_t stride =
	    threadStruct->inEVBMode_ ? evbN : (threadStruct->skipBy32_ ? 32 : 1);
	const bool     useSourceSet = threadStruct->inEVBMode_ || merging;
	const uint16_t srcKey =
	    (uint16_t(sourceGroup) << 8) | uint16_t(subevent->GetHeader()->source_dtc_id);
	if(threadStruct->inEVBMode_ && !threadStruct->evbTagSynced_)
	{
		// The first subevent after (re)start defines this DTC's starting tag; its tags are
		// then effTag, effTag+N, ...  This removes any dependence on the EVB registers
		// having been programmed before the buffer test thread was launched.
		threadStruct->nextEventWindowTag_ = effTag;
		threadStruct->expectedEventTag_   = effTag;
		threadStruct->evbSourcesSeenForTag_.clear();
		threadStruct->evbTagSynced_ = true;
	}
	bool tagOK = (threadStruct->nextEventWindowTag_ == effTag);
	if(useSourceSet && tagOK)
	{
		if(!threadStruct->evbSourcesSeenForTag_.insert(srcKey).second)
			tagOK = false;  // duplicate delivery of this tag from the same source
	}
	if(!tagOK)
	{
		++(threadStruct->mismatchedEventTagsCount_);
		std::stringstream ostr;
		ostr << "Mismatched event tag. Expected = " << threadStruct->nextEventWindowTag_
		     << " (0x" << std::hex << std::setw(4) << std::setfill('0')
		     << threadStruct->nextEventWindowTag_ << "), Received = " << std::dec
		     << effTag << " (0x" << std::hex << std::setw(4) << std::setfill('0')
		     << effTag << ")" << std::dec;
		if(tagOffset)
			ostr << " (raw EWT=" << rxTag << ", offset -" << tagOffset << ")";
		if(sourceGroup)
			ostr << " [via " << threadStruct->otherDTCUID_ << "]";
		__GEN_COUTT__ << ostr.str();
		if(threadStruct->mismatchedEventTagJumps_.size() <
		   100)  //else too many, stop recording
			threadStruct->mismatchedEventTagJumps_.push_back(
			    std::make_pair<uint64_t, uint64_t>(threadStruct->nextEventWindowTag_,
			                                       uint64_t(effTag)));
		else
			__GEN_COUTT__ << "Too many mismatches ("
			              << threadStruct->mismatchedEventTagJumps_.size()
			              << "), not recording this one." << __E__;

		if(threadStruct->activeMatch_)
		{
			__SS__ << ostr.str();
			__SS_THROW__;
		}
		//to freeze TRACE
		//TRACE_CNTL("modeM",0); // "freeze" like command line 'tmodeM 0'
		// TRACE_CNTL("modeM",1); // "unfreeze" like command line 'tmodeM 1'
	}
#endif

	if(useSourceSet)
	{
		if(!tagOK)
		{
			// resync on the received tag: treat this delivery as the first source for it
			threadStruct->evbSourcesSeenForTag_.clear();
			threadStruct->evbSourcesSeenForTag_.insert(srcKey);
			threadStruct->nextEventWindowTag_ = effTag;
		}
		if(threadStruct->evbSourcesSeenForTag_.size() >= expectedSources)
		{
			// all sources delivered this tag: advance to DTC_0's next base tag
			threadStruct->evbSourcesSeenForTag_.clear();
			threadStruct->nextEventWindowTag_ = effTag + stride;
		}
	}
	else
		threadStruct->nextEventWindowTag_ = effTag + stride;

	// print the subevent header
	// ostr << subevent->GetHeader()->toJson() << std::endl;
	__GEN_COUTT__ << subevent->GetHeader()->toJson() << __E__;

	//start mutex scope to change non-atomic status counters
	std::lock_guard<std::mutex> lock(threadStruct->lock_);

	bool currentSubrunBit = (subevent->GetHeader()->event_mode >> 33) & 1;
	__GEN_COUTT__ << "event_mode=0x" << std::hex << subevent->GetHeader()->event_mode
	              << std::dec << " subrunBit=" << currentSubrunBit
	              << " lastSubrunBit=" << threadStruct->lastSubrunBit_
	              << " subrunTransitionCount=" << threadStruct->subrunTransitionCount_;
	if(currentSubrunBit != threadStruct->lastSubrunBit_)
	{
		++(threadStruct->subrunTransitionCount_);
		threadStruct->lastSubrunBit_ = currentSubrunBit;
	}

	if(threadStruct->transferStartTime_ ==
	   std::chrono::steady_clock::time_point::min())  //init start time
		threadStruct->transferStartTime_ = std::chrono::steady_clock::now();

	threadStruct->totalSubeventBytesTransferred_ +=
	    sizeof(DTCLib::DTC_SubEventHeader);  //for subevent header

#if 1

	bool doSaveSubevent = threadStruct->saveBinaryData_;
	if(threadStruct->packetThresholdToSave_ > 0)
	{
		//check if payload packet thershold is met
		// iterate over the data blocks and count packets
		uint32_t                           payloadPackets = 0;
		std::vector<DTCLib::DTC_DataBlock> dataBlocks     = subevent->GetDataBlocks();
		for(unsigned int j = 0; j < dataBlocks.size(); ++j)
		{
			// print the data block header
			DTCLib::DTC_DataHeaderPacket* dataHeader = dataBlocks[j].GetHeader().get();
			payloadPackets += (dataHeader->GetByteCount() - 16) / 16;
		}  //end payload packet count

		if(payloadPackets < threadStruct->packetThresholdToSave_)
			doSaveSubevent = false;
	}

	__GEN_COUTTV__(doSaveSubevent);
	__GEN_COUTTV__(threadStruct->saveSubeventHeadersToBinaryData_);

	//save raw subevent header
	if(threadStruct->saveSubeventHeadersToBinaryData_ && doSaveSubevent)
	{
		++(threadStruct->savedCount_);

		auto dataPtr = reinterpret_cast<const uint8_t*>(subevent->GetHeader());
		for(uint32_t l = 0; l < sizeof(DTCLib::DTC_SubEventHeader); l += 4)
		{
			if(threadStruct->fp_)
				fwrite(&dataPtr[l], sizeof(uint32_t), 1, threadStruct->fp_);
			// ostr << "\t0x" << std::hex << std::setw(8) << std::setfill('0') << *((uint32_t *)(&(dataPtr[l]))) << std::endl;
		}
	}  //end save raw subevent header

	// check if there is an error on the link in the subevent header
	for(auto r : DTCLib::DTC_ROC_Links)
	{
		if(subevent->GetHeader()->getLinkStatus(r) > 0)
		{
			// ostr << "Error: " << std::endl;

			std::bitset<8> link_status(subevent->GetHeader()->getLinkStatus(r));
			if(link_status.test(0))
			{
				++(threadStruct->rocFragmentTimeoutsCount_[r]);

				if(threadStruct->rocLinkEnabledLatch_
				       [r])  //only consider the timeout an error, if link is active
					++(threadStruct->rocFragmentErrorsCount_[r]);

				// ostr << "ROC Timeout Error!" << std::endl;
			}
			else
				++(threadStruct->rocFragmentErrorsCount_[r]);

			// if (link0_status.test(2))
			// {
			//	// ostr << "Packet sequence number Error!" << std::endl;
			// }
			// if (link0_status.test(3))
			// {
			//	// ostr << "CRC Error!" << std::endl;
			// }
			// if (link0_status.test(6))
			// {
			//	// ostr << "Fatal Error!" << std::endl;
			// }
		}
	}  //end link status error check

#endif

	// print the number of data blocks
	// ostr << "Number of Data Block (ROC Fragments): " << subevent->GetDataBlockCount() << std::endl;

	// iterate over the data blocks
	std::vector<DTCLib::DTC_DataBlock> dataBlocks = subevent->GetDataBlocks();
	__GEN_COUTTV__(dataBlocks.size());
	if(dataBlocks.size() != 6)
	{
		__GEN_SS__ << "Unexpected number of ROC fragments found in subevent (EWT="
		           << subevent->GetEventWindowTag() << "): " << dataBlocks.size()
		           << " ROC fragments found (expected 6)";
		__GEN_SS_THROW__;
	}

	__COUTTV__(doSaveSubevent);
	for(unsigned int j = 0; j < dataBlocks.size(); ++j)
	{
		// print the data block header
		DTCLib::DTC_DataHeaderPacket* dataHeader = dataBlocks[j].GetHeader().get();
		++(threadStruct->rocFragmentsCount_[dataHeader->GetLinkID()]);
		if(threadStruct->inEVBMode_ || merging)
		{
			// per-source count: in EVB mode every event carries one subevent from each source
			// DTC, so a per-link total sums over sources and reads N x the event count
			auto& v = threadStruct->evbRocFragmentsBySource_[srcKey];
			if(v.size() < 6)
				v.assign(6, 0);
			++v[dataHeader->GetLinkID()];
		}

		// ~~~	The Data Header Packet Status 8-bit field is defined as follows ~~~
		// Bit Position	Definition
		// 0	“Event Window has Data” flag indicates detector data present, else No Data for Event Window.
		// 1	“Invalid Event Window Request” flag indicates the ROC did not receive a Heartbeat packet corresponding to this Data Request.
		// 2	“I am corrupt” flag indicates the ROC has lost data or the ability to conduct detector readout has been compromised.
		// 3	“Timeout” flag indicates ROC retrieval of data did not respond before timeout occurred.
		// 4	“Overflow” flag indicates data is good, but not all data could be sent.
		// 7:5	Reserved

#if 1
		if((dataHeader->GetStatus() >> 3) & 1)
			++(threadStruct->rocHeaderTimeoutsCount_[dataHeader->GetLinkID()]);

		// print the data block ROC fragment header raw data
		{
			auto dataPtr =
			    reinterpret_cast<const uint8_t*>(dataBlocks[j].GetRawBufferPointer());
			// ostr << "Data header raw:" << std::endl;
			for(int l = 0; l < 16; l += 4)
			{
				if(doSaveSubevent && threadStruct->fp_)
					fwrite(&dataPtr[l], sizeof(uint32_t), 1, threadStruct->fp_);
				// ostr << "\t0x" << std::hex << std::setw(8) << std::setfill('0') << *((uint32_t *)(&(dataPtr[l]))) << std::endl;
			}
		}
#endif

		// print the data block payload raw data
		{
			threadStruct->rocPayloadByteCount_[dataHeader->GetLinkID()] +=
			    dataHeader->GetByteCount() - 16;
			if(threadStruct->inEVBMode_ || merging)
			{
				auto& v = threadStruct->evbRocPayloadBytesBySource_[srcKey];
				if(v.size() < 6)
					v.assign(6, 0);
				v[dataHeader->GetLinkID()] += dataHeader->GetByteCount() - 16;
			}
			threadStruct->totalSubeventBytesTransferred_ +=
			    dataHeader->GetByteCount();           //for Data Header + Payload
			if(dataHeader->GetByteCount() - 16 == 0)  //count empty payloads
				++(threadStruct->rocPayloadEmptyCount_[dataHeader->GetLinkID()]);
			if(threadStruct->checkROCEmulatorData_)
				checkROCEmulatorBlock(
				    *threadStruct,
				    *dataHeader,
				    dataBlocks[j],
				    static_cast<uint8_t>(subevent->GetHeader()->source_dtc_id),
				    rxTag);

#if 1
			auto dataPtr = reinterpret_cast<const uint8_t*>(dataBlocks[j].GetData());

			__GEN_COUTTV__(dataHeader->GetByteCount() - 16);
			// if(displayPayloadAtGUI) ostr << "Data payload:" << std::endl;
			for(int l = 0; l < dataHeader->GetByteCount() - 16; l += 4)
			{
				if(doSaveSubevent && threadStruct->fp_)
					fwrite(&dataPtr[l], sizeof(uint32_t), 1, threadStruct->fp_);
				// if(displayPayloadAtGUI) ostr << "\t0x" << std::hex << std::setw(8) << std::setfill('0') << *((uint32_t *)(&(dataPtr[l]))) << std::endl;
			}
#endif
		}

		__GEN_COUTT__ << "Link-" << dataHeader->GetLinkID() << " Fragment #"
		              << threadStruct->rocFragmentsCount_[dataHeader->GetLinkID()]
		              << "\n"
		                 " Timeout #"
		              << threadStruct->rocHeaderTimeoutsCount_[dataHeader->GetLinkID()]
		              << "\n"
		                 " Empty #"
		              << threadStruct->rocPayloadEmptyCount_[dataHeader->GetLinkID()]
		              << "\n"
		              << dataHeader->toJSON() << __E__;
	}  //end Data Block ROC fragment loop

	// ostr << std::endl << std::endl;

	//update end time
	threadStruct->transferEndTime_ = std::chrono::steady_clock::now();
}  //end handleDetachedSubevent()

//==============================================================================
// detachedBufferTestThread
void DTCFrontEndInterface::detachedBufferTestThread(
    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct> threadStruct)
try
{
	//use mfSubject_ to label FE UID in GEN output macros
	std::string mfSubject_ = LOCAL_COUT_HDR;
	__GEN_COUT__ << "Buffer test thread established..." << __E__;

	if(threadStruct->fp_)
	{
		__GEN_SS__ << "Impossible?! File pointer already initialized?" << __E__;
		__GEN_SS_THROW__;
	}

	if(threadStruct->saveBinaryData_)
	{
		if(threadStruct->saveBinaryDataFilename_ == "Default" ||
		   threadStruct->saveBinaryDataFilename_ == "")
		{
			std::string filename = "macroOutput_" + std::to_string(time(0)) + "_" +
			                       std::to_string(clock()) + ".bin";
			threadStruct->saveBinaryDataFilename_ = filename;
		}
		else  //sanitize string
		{
			std::string tmp = "";
			for(const auto& c : threadStruct->saveBinaryDataFilename_)
				if(c == '/' || c == '\\')
					continue;
				else
					tmp += c;
			if(threadStruct->thisDTC_)
				threadStruct->saveBinaryDataFilename_ =
				    threadStruct->thisDTC_->getDeviceUID() + "_" + tmp;
			else
				threadStruct->saveBinaryDataFilename_ = "SIM_" + tmp;
		}
		__GEN_COUTV__(std::string(__ENV__("OTSDAQ_DATA")) + "/" +
		              threadStruct->saveBinaryDataFilename_);
		threadStruct->fp_ = fopen((std::string(__ENV__("OTSDAQ_DATA")) + "/" +
		                           threadStruct->saveBinaryDataFilename_)
		                              .c_str(),
		                          "wb");
		if(!threadStruct->fp_)
		{
			__GEN_SS__ << "Failed to open file to save macro output '"
			           << (std::string(__ENV__("OTSDAQ_DATA")) + "/" +
			               threadStruct->saveBinaryDataFilename_)
			           << "'..." << __E__;
			__GEN_SS_THROW__;
		}
	}
	//start with clean release
	if(threadStruct->thisDTC_)
	{
		threadStruct->releaseAllComplete_ = false;  // arm flag before the release
		threadStruct->thisDTC_->ReleaseAllBuffers(DTC_DMA_Engine_DAQ);
		if(threadStruct->mergeMode_ != DetachedMergeMode::Off && threadStruct->otherDTC_)
		{
			threadStruct->otherDTC_->ReleaseAllBuffers(DTC_DMA_Engine_DAQ);
			if(threadStruct->inEVBMode_)
				threadStruct->otherDTC_->ResetEVBAssembly();
		}
		threadStruct->releaseAllComplete_ = true;
		__GEN_COUTT__ << "ReleaseAllBuffers called!" << __E__;

		//latch link enable status for use in accounting (ignoring timeout errors)
		auto regVal = threadStruct->thisDTC_->ReadLinkEnabledData();
		for(auto r : DTCLib::DTC_ROC_Links)
		{
			auto re = threadStruct->thisDTC_->ReadLinkEnabled(r, regVal);
			if(re.TransmitEnable && re.ReceiveEnable)
				threadStruct->rocLinkEnabledLatch_[r] = true;
			else
				threadStruct->rocLinkEnabledLatch_[r] = false;
		}
		__GEN_COUTV__(StringMacros::mapToString(threadStruct->rocLinkEnabledLatch_));
	}

	std::vector<std::unique_ptr<DTCLib::DTC_Event>>    events;
	std::vector<std::unique_ptr<DTCLib::DTC_SubEvent>> subevents;
	uint64_t                                           ii = 0;

	// start mutex scope
	{
		std::lock_guard<std::mutex> lock(threadStruct->lock_);
		threadStruct->nextEventWindowTag_.store(
		    threadStruct->expectedEventTag_.load(std::memory_order_relaxed),
		    std::memory_order_relaxed);
		__GEN_COUT_INFO__
		    << "Starting detached buffer test thread looking for Event Window Tag = "
		    << threadStruct->nextEventWindowTag_ << std::endl;

		threadStruct->error_                    = "";
		threadStruct->eventsCount_              = 0;
		threadStruct->subeventsCount_           = 0;
		threadStruct->mismatchedEventTagsCount_ = 0;
		threadStruct->mismatchedEventTagJumps_.clear();
		threadStruct->evbSourcesSeenForTag_.clear();
		threadStruct->evbTagSynced_            = false;
		threadStruct->evbStickyErrorsSeen_     = 0;
		threadStruct->evbTrafficStarted_       = false;
		threadStruct->evbStatusReadFailed_     = false;
		threadStruct->evbSelfThrottlePolls_    = 0;
		threadStruct->evbDMABackpressurePolls_ = 0;
		threadStruct->evbCreditThrottlePolls_  = 0;
		threadStruct->evbRxBufferHighPolls_    = 0;
		threadStruct->evbStatusPolls_          = 0;
		for(auto& liveBitPolls : threadStruct->evbLiveBitPolls_)
			liveBitPolls = 0;
		threadStruct->evbFirstStickyValid_   = false;
		threadStruct->evbFirstStickyMask_    = 0;
		threadStruct->evbBit12SnapshotValid_ = false;
		threadStruct->evbBit12Snapshot_      = 0;
		threadStruct->evbLoopReaderNs_       = 0;
		threadStruct->evbLoopStatusPollNs_   = 0;
		threadStruct->evbLoopHandlingNs_     = 0;
		threadStruct->evbLoopIterations_     = 0;
		threadStruct->evbRocFragmentsBySource_.clear();
		threadStruct->evbRocPayloadBytesBySource_.clear();
		if(threadStruct->inEVBMode_ && threadStruct->thisDTC_)
		{
			threadStruct->thisDTC_->ResetEVBAssembly();
			threadStruct->thisDTC_->SetEVBDrainOnly(threadStruct->evbDrainOnly_);
			if(threadStruct->otherDTC_)
				threadStruct->otherDTC_->SetEVBDrainOnly(threadStruct->evbDrainOnly_);
			if(threadStruct->evbDrainOnly_)
				__GEN_COUT_INFO__
				    << "EVB DRAIN-ONLY mode: FAFA chunks are walked and released without "
				       "event assembly; the report shows the software sink ceiling."
				    << __E__;
			if(threadStruct->evbDrainOnly_ && threadStruct->checkROCEmulatorData_)
				__GEN_COUT_WARN__ << "Check ROC Emulator Data is ignored in EVB "
				                     "drain-only mode (no subevents are decoded)."
				                  << __E__;
		}
		threadStruct->subrunTransitionCount_             = 0;
		threadStruct->lastSubrunBit_                     = false;
		threadStruct->rocFragmentsCount_                 = {0, 0, 0, 0, 0, 0};
		threadStruct->rocPayloadEmptyCount_              = {0, 0, 0, 0, 0, 0};
		threadStruct->rocEmulatorDataErrorsCount_        = {0, 0, 0, 0, 0, 0};
		threadStruct->rocEmulatorPacketCountErrorsCount_ = {0, 0, 0, 0, 0, 0};
		threadStruct->rocEmulatorExpectedPackets_        = -1;
		threadStruct->rocEmulatorNextCounter_.clear();
		threadStruct->rocEmulatorFirstErrors_.clear();
		threadStruct->rocFragmentTimeoutsCount_      = {0, 0, 0, 0, 0, 0};
		threadStruct->rocFragmentErrorsCount_        = {0, 0, 0, 0, 0, 0};
		threadStruct->rocHeaderTimeoutsCount_        = {0, 0, 0, 0, 0, 0};
		threadStruct->rocPayloadByteCount_           = {0, 0, 0, 0, 0, 0};
		threadStruct->evbChunksCount_                = 0;
		threadStruct->evbTotalDataWordsRead_         = 0;
		threadStruct->evbCloseFillersCount_          = 0;
		threadStruct->evbFramingErrors_              = 0;
		threadStruct->totalSubeventBytesTransferred_ = 0;
		threadStruct->transferStartTime_ = std::chrono::steady_clock::time_point::min();
		threadStruct->transferEndTime_   = std::chrono::steady_clock::time_point::min();
		resetDetachedMergeState(threadStruct);
	}

	uint64_t lastCount = 0;
	uint64_t lastDrainedBytes =
	    0;  // EVB drain-only mode: DTC cumulative chunk bytes at last iteration
	uint64_t lastDrainedProgressMark =
	    0;  // EVB drain-only mode: last progress line (100 MB steps)

	// EVB mode: per-iteration 0x9370 sample; logged only on change, and the first idle
	// iteration after data stops is kept for the abort report (see evbErrAtStallOnset_)
	uint32_t lastEvbErr                    = 0;
	bool     lastEvbErrValid               = false;
	bool     lastMissingFrontier           = false;
	bool     lastStatusReadFailed          = false;
	threadStruct->evbErrAtStallOnsetValid_ = false;
	threadStruct->evbStallAtStartValid_    = false;
	threadStruct->evbStallAtEndValid_      = false;
	for(auto& total : threadStruct->evbStallAccumulated_)
		total = 0;

	// Known checker-defect bits for this bitfile (see evbKnownDefectMask), plus any bits the
	// operator excluded for this session (copied into the struct at Start); excluded from
	// run validity only, still shown in every report.
	threadStruct->evbStickyIgnoreMask_ =
	    evbKnownDefectMask(threadStruct->thisDTC_) |
	    evbRecoveredLossMask(threadStruct->thisDTC_) |
	    (threadStruct->evbOperatorIgnoreMask_ & DTCLib::EVBDefinedErrorMask);

	//------------------------
	while(threadStruct->thisDTC_ && !threadStruct->exitThread_)
	{
		//check for new starting event tag
		{
			if(threadStruct->resetStartEventTag_)
			{
				if(threadStruct->doNotResetCounters_)
					__GEN_COUT_INFO__
					    << "NOT Resetting counters; previous status was as follows: \n"
					    << (threadStruct->inEVBMode_
					            ? getDetachedBufferTestEVBStatus(threadStruct)
					            : getDetachedBufferTestStatus(threadStruct))
					    << __E__;
				else
					__GEN_COUT_INFO__
					    << "Resetting counters; previous status was as follows: \n"
					    << (threadStruct->inEVBMode_
					            ? getDetachedBufferTestEVBStatus(threadStruct)
					            : getDetachedBufferTestStatus(threadStruct))
					    << __E__;

				// start mutex scope
				{
					std::lock_guard<std::mutex> lock(threadStruct->lock_);
					threadStruct->nextEventWindowTag_.store(
					    threadStruct->expectedEventTag_.load(std::memory_order_relaxed),
					    std::memory_order_relaxed);
					__GEN_COUT_INFO__
					    << "Restarting detached buffer test thread looking for "
					       "Event Window Tag = "
					    << threadStruct->nextEventWindowTag_ << std::endl;

					__GEN_COUTV__(threadStruct->saveBinaryDataFilename_);

					//reset counts and (re)open file
					if(!threadStruct->doNotResetCounters_)
					{
						//close and reopen file
						if(threadStruct->fp_)
						{
							fclose(threadStruct->fp_);
							threadStruct->fp_ = nullptr;
						}

						if(threadStruct->saveBinaryData_)
						{
							if(threadStruct->saveBinaryDataFilename_ == "Default" ||
							   threadStruct->saveBinaryDataFilename_ == "")
							{
								std::string filename = "macroOutput_" +
								                       std::to_string(time(0)) + "_" +
								                       std::to_string(clock()) + ".bin";
								threadStruct->saveBinaryDataFilename_ = filename;
							}
							else  //sanitize string
							{
								std::string tmp = "";
								for(const auto& c : threadStruct->saveBinaryDataFilename_)
									if(c == '/' || c == '\\')
										continue;
									else
										tmp += c;
								if(threadStruct->thisDTC_)
									threadStruct->saveBinaryDataFilename_ =
									    threadStruct->thisDTC_->getDeviceUID() + "_" +
									    tmp;
								else
									threadStruct->saveBinaryDataFilename_ = "SIM_" + tmp;
							}
							__GEN_COUTV__(std::string(__ENV__("OTSDAQ_DATA")) + "/" +
							              threadStruct->saveBinaryDataFilename_);
							threadStruct->fp_ =
							    fopen((std::string(__ENV__("OTSDAQ_DATA")) + "/" +
							           threadStruct->saveBinaryDataFilename_)
							              .c_str(),
							          "wb");
							if(!threadStruct->fp_)
							{
								__SS__ << "Failed to open file to save macro output '"
								       << (std::string(__ENV__("OTSDAQ_DATA")) + "/" +
								           threadStruct->saveBinaryDataFilename_)
								       << "'..." << __E__;
								__SS_THROW__;
							}
						}

						threadStruct->error_                    = "";
						threadStruct->eventsCount_              = 0;
						threadStruct->subeventsCount_           = 0;
						threadStruct->mismatchedEventTagsCount_ = 0;
						threadStruct->mismatchedEventTagJumps_.clear();
						threadStruct->evbSourcesSeenForTag_.clear();
						threadStruct->evbTagSynced_            = false;
						threadStruct->evbStickyErrorsSeen_     = 0;
						threadStruct->evbTrafficStarted_       = false;
						threadStruct->evbStatusReadFailed_     = false;
						threadStruct->evbSelfThrottlePolls_    = 0;
						threadStruct->evbDMABackpressurePolls_ = 0;
						threadStruct->evbCreditThrottlePolls_  = 0;
						threadStruct->evbRxBufferHighPolls_    = 0;
						threadStruct->evbStatusPolls_          = 0;
						for(auto& liveBitPolls : threadStruct->evbLiveBitPolls_)
							liveBitPolls = 0;
						threadStruct->evbFirstStickyValid_   = false;
						threadStruct->evbFirstStickyMask_    = 0;
						threadStruct->evbBit12SnapshotValid_ = false;
						threadStruct->evbBit12Snapshot_      = 0;
						threadStruct->evbLoopReaderNs_       = 0;
						threadStruct->evbLoopStatusPollNs_   = 0;
						threadStruct->evbLoopHandlingNs_     = 0;
						threadStruct->evbLoopIterations_     = 0;
						threadStruct->evbRocFragmentsBySource_.clear();
						threadStruct->evbRocPayloadBytesBySource_.clear();
						if(threadStruct->inEVBMode_ && threadStruct->thisDTC_)
						{
							threadStruct->thisDTC_->ResetEVBAssembly();
							threadStruct->thisDTC_->SetEVBDrainOnly(
							    threadStruct->evbDrainOnly_);
							if(threadStruct->otherDTC_)
								threadStruct->otherDTC_->SetEVBDrainOnly(
								    threadStruct->evbDrainOnly_);
							lastDrainedBytes        = 0;
							lastDrainedProgressMark = 0;
						}
						if(threadStruct->inEVBMode_ &&
						   threadStruct->mergeMode_ != DetachedMergeMode::Off &&
						   threadStruct->otherDTC_)
							threadStruct->otherDTC_->ResetEVBAssembly();
						resetDetachedMergeState(threadStruct);
						threadStruct->subrunTransitionCount_      = 0;
						threadStruct->lastSubrunBit_              = false;
						threadStruct->rocFragmentsCount_          = {0, 0, 0, 0, 0, 0};
						threadStruct->rocPayloadEmptyCount_       = {0, 0, 0, 0, 0, 0};
						threadStruct->rocEmulatorDataErrorsCount_ = {0, 0, 0, 0, 0, 0};
						threadStruct->rocEmulatorPacketCountErrorsCount_ = {
						    0, 0, 0, 0, 0, 0};
						threadStruct->rocEmulatorExpectedPackets_ = -1;
						threadStruct->rocEmulatorNextCounter_.clear();
						threadStruct->rocEmulatorFirstErrors_.clear();
						threadStruct->rocFragmentTimeoutsCount_      = {0, 0, 0, 0, 0, 0};
						threadStruct->rocFragmentErrorsCount_        = {0, 0, 0, 0, 0, 0};
						threadStruct->rocHeaderTimeoutsCount_        = {0, 0, 0, 0, 0, 0};
						threadStruct->rocPayloadByteCount_           = {0, 0, 0, 0, 0, 0};
						threadStruct->evbChunksCount_                = 0;
						threadStruct->evbTotalDataWordsRead_         = 0;
						threadStruct->evbCloseFillersCount_          = 0;
						threadStruct->evbFramingErrors_              = 0;
						threadStruct->totalSubeventBytesTransferred_ = 0;
						threadStruct->transferStartTime_ =
						    std::chrono::steady_clock::time_point::min();
						threadStruct->transferEndTime_ =
						    std::chrono::steady_clock::time_point::min();
					}
					else  //do not reset counters and do not close file unless no longer saving binary data
					{
						//close and reopen file
						if(!threadStruct->saveBinaryData_ && threadStruct->fp_)
						{
							fclose(threadStruct->fp_);
							threadStruct->fp_ = nullptr;
							__GEN_COUT__ << "Binary file closed." << __E__;
						}
					}

					threadStruct->resetStartEventTag_ = false;  //clear mailbox
				}

				lastEvbErrValid                        = false;
				lastMissingFrontier                    = false;
				lastStatusReadFailed                   = false;
				threadStruct->evbErrAtStallOnsetValid_ = false;
				threadStruct->evbStallAtStartValid_    = false;
				threadStruct->evbStallAtEndValid_      = false;
				for(auto& total : threadStruct->evbStallAccumulated_)
					total = 0;

				//release buffers for restart
				if(threadStruct->thisDTC_)
				{
					threadStruct->releaseAllComplete_ =
					    false;  // arm flag before the release
					threadStruct->thisDTC_->ReleaseAllBuffers(DTC_DMA_Engine_DAQ);
					if(threadStruct->mergeMode_ != DetachedMergeMode::Off &&
					   threadStruct->otherDTC_)
						threadStruct->otherDTC_->ReleaseAllBuffers(DTC_DMA_Engine_DAQ);
					threadStruct->releaseAllComplete_ = true;
					__GEN_COUTT__ << "ReleaseAllBuffers called!" << __E__;

					//latch link enable status for use in accounting (ignoring timeout errors)
					threadStruct->rocLinkEnabledLatch_.clear();
					auto regVal = threadStruct->thisDTC_->ReadLinkEnabledData();
					for(auto r : DTCLib::DTC_ROC_Links)
					{
						auto re = threadStruct->thisDTC_->ReadLinkEnabled(r, regVal);
						if(re.TransmitEnable && re.ReceiveEnable)
							threadStruct->rocLinkEnabledLatch_[r] = true;
						else
							threadStruct->rocLinkEnabledLatch_[r] = false;
					}
					__GEN_COUTV__(
					    StringMacros::mapToString(threadStruct->rocLinkEnabledLatch_));
				}
			}

		}  //done with check for starting event window tag

		if(threadStruct->inEVBMode_)
		{
			// hw agent 2026-11-06: one poll right after the readers start, before any traffic
			if(ii == 0)
				__GEN_COUT_WARN__
				    << "EVB TX rewind diag at READER START (before traffic): "
				    << formatEVBTxRewindDiag(threadStruct->thisDTC_) << __E__;
			__GEN_COUTT__ << "get the data requested via ->GetEVBDataAsEvents(...)"
			              << " nextEventWindowTag=" << threadStruct->nextEventWindowTag_
			              << " iteration=" << ii
			              << " subeventsCount=" << threadStruct->subeventsCount_;

			if(threadStruct->exitThread_)
			{
				__GEN_COUT_INFO__ << "exitThread received in Buffer Test" << __E__;
				break;
			}
			auto loopLapStart = std::chrono::steady_clock::now();
			auto loopLap      = [&loopLapStart](std::atomic<uint64_t>& accumulator) {
				const auto now = std::chrono::steady_clock::now();
				accumulator += std::chrono::duration_cast<std::chrono::nanoseconds>(
				                   now - loopLapStart)
				                   .count();
				loopLapStart = now;
			};
			++threadStruct->evbLoopIterations_;
			auto events = threadStruct->thisDTC_->GetEVBDataAsEvents(
			    DTCLib::DTC_EventWindowTag(threadStruct->nextEventWindowTag_),
			    false /* EWT match */);

			// merge modes: also drain DTC_1 through the borrowed handle (non-blocking)
			const bool merging = threadStruct->mergeMode_ != DetachedMergeMode::Off &&
			                     threadStruct->otherDTC_;
			std::vector<std::shared_ptr<DTCLib::DTC_Event>> events1;
			if(merging)
				events1 = threadStruct->otherDTC_->GetEVBDataAsEvents(
				    DTCLib::DTC_EventWindowTag(), false /* EWT match */);
			loopLap(threadStruct->evbLoopReaderNs_);

			// Drain-only mode: no events are produced, so the data-rate bookkeeping that
			// handleDetachedSubevent() normally does is driven by the chunk bytes the reader saw.
			uint64_t drainedDeltaBytes = 0;
			if(threadStruct->evbDrainOnly_)
			{
				uint64_t drainedTotalBytes = threadStruct->thisDTC_->GetEVBDrainedBytes();
				if(merging)
					drainedTotalBytes += threadStruct->otherDTC_->GetEVBDrainedBytes();
				drainedDeltaBytes =
				    drainedTotalBytes >= lastDrainedBytes
				        ? drainedTotalBytes - lastDrainedBytes
				        : drainedTotalBytes;  // reader counters were reset
				lastDrainedBytes = drainedTotalBytes;
				if(drainedDeltaBytes)
				{
					if(threadStruct->transferStartTime_ ==
					   std::chrono::steady_clock::time_point::min())
						threadStruct->transferStartTime_ =
						    std::chrono::steady_clock::now();
					threadStruct->transferEndTime_ = std::chrono::steady_clock::now();
					threadStruct->totalSubeventBytesTransferred_ += drainedDeltaBytes;
					if(drainedTotalBytes / (100ull * 1000 * 1000) !=
					   lastDrainedProgressMark)
					{
						lastDrainedProgressMark =
						    drainedTotalBytes / (100ull * 1000 * 1000);
						__GEN_COUT__ << "EVB drain-only: " << drainedTotalBytes / 1000000
						             << " MB drained in "
						             << threadStruct->thisDTC_->GetEVBDMABuffersRead()
						             << " DMA buffers at iteration #" << ii << __E__;
					}
				}
			}
			const bool dataThisIteration =
			    !events.empty() || !events1.empty() || drainedDeltaBytes != 0;

			++ii;

			try
			{
				// One 0x9370 snapshot drives validity, decoding and stall diagnostics.
				const uint32_t evbErr = readEVBBufferTestStatus(threadStruct->thisDTC_);
				threadStruct->evbStickyErrorsSeen_.fetch_or(
				    evbErr & DTCLib::EVBDefinedErrorMask &
				    ~threadStruct->evbStickyIgnoreMask_);
				++threadStruct->evbStatusPolls_;
				if(evbErr & (1u << 17))
					++threadStruct->evbSelfThrottlePolls_;
				if(evbErr & (1u << 23))
					++threadStruct->evbDMABackpressurePolls_;
				if(evbErr & (1u << 18))
					++threadStruct->evbCreditThrottlePolls_;
				if(evbErr & (1u << 22))
					++threadStruct->evbRxBufferHighPolls_;
				for(unsigned int liveBit = 16; liveBit < 24; ++liveBit)
					if(evbErr & (1u << liveBit))
						++threadStruct->evbLiveBitPolls_[liveBit - 16];
				if(!threadStruct->evbTrafficStarted_)
				{
					// Do not wait for a complete event: a missing peer may prevent any
					// event from completing. Word counters are since the coordinated reset.
					if(dataThisIteration ||
					   threadStruct->thisDTC_->ReadEVBROCInputWords() != 0 ||
					   threadStruct->thisDTC_->ReadEVBGBERXWords() != 0)
					{
						threadStruct->evbTrafficStarted_ = true;
						threadStruct->evbTrafficStartTime_ =
						    std::chrono::steady_clock::now();
						{
							std::lock_guard<std::mutex> offsetRowLock(
							    threadStruct->evbOffsetRowLock_);
							threadStruct->evbOffsetRowSnapshots_.clear();
							threadStruct->evbOffsetRowLastSnapshotTime_ =
							    threadStruct->evbTrafficStartTime_;
						}
					}
				}
				{
					const uint32_t stickyNow = evbErr & DTCLib::EVBDefinedErrorMask &
					                           ~threadStruct->evbStickyIgnoreMask_;
					if((evbErr & (1u << 12)) && !threadStruct->evbBit12SnapshotValid_)
					{
						threadStruct->evbBit12Snapshot_ = evbErr;
						threadStruct->evbBit12AfterTrafficUs_ =
						    threadStruct->evbTrafficStarted_
						        ? std::chrono::duration_cast<std::chrono::microseconds>(
						              std::chrono::steady_clock::now() -
						              threadStruct->evbTrafficStartTime_)
						              .count()
						        : -1;
						threadStruct->evbBit12SnapshotValid_ = true;
						__GEN_COUT_WARN__
						    << "EVB bit 12 (RX frame size) first seen: 0x9370 = 0x"
						    << std::hex << std::setw(8) << std::setfill('0') << evbErr
						    << std::dec << std::setfill(' ')
						    << "; sender-side bits at this poll: bit 10 "
						    << ((evbErr >> 10) & 1u) << ", bit 11 "
						    << ((evbErr >> 11) & 1u) << ", bit 9 " << ((evbErr >> 9) & 1u)
						    << "; iteration #" << ii << ", SubEvents received so far = "
						    << threadStruct->subeventsCount_ << __E__;
					}
					if(stickyNow && !threadStruct->evbFirstStickyValid_)
					{
						threadStruct->evbFirstStickyMask_ = stickyNow;
						threadStruct->evbFirstStickyAfterTrafficUs_ =
						    threadStruct->evbTrafficStarted_
						        ? std::chrono::duration_cast<std::chrono::microseconds>(
						              std::chrono::steady_clock::now() -
						              threadStruct->evbTrafficStartTime_)
						              .count()
						        : -1;
						threadStruct->evbFirstStickyIteration_ = ii;
						threadStruct->evbFirstStickySubevents_ =
						    threadStruct->subeventsCount_.load();
						threadStruct->evbFirstStickyValid_ = true;
						__GEN_COUT_WARN__
						    << "EVB first sticky error latch: 0x" << std::hex
						    << std::setw(4) << std::setfill('0') << stickyNow << std::dec
						    << std::setfill(' ') << " at iteration #" << ii
						    << ", SubEvents received so far = "
						    << threadStruct->subeventsCount_ << ", "
						    << (threadStruct->evbTrafficStarted_
						            ? std::to_string(
						                  threadStruct->evbFirstStickyAfterTrafficUs_ /
						                  1000.0) +
						                  " ms after traffic start"
						            : std::string("before traffic was seen"))
						    << __E__;
					}
					// hw agent 2026-11-10: whenever a new sticky bit appears on this DTC, log
					// 0x9264 / 0x9268 / 0x9174 / 0x9274 with the subevent count (the log line
					// carries the time).  Bits excluded from run validity count here too.
					const uint32_t stickyBitsNow = evbErr & DTCLib::EVBDefinedErrorMask;
					const uint32_t newStickyBits =
					    lastEvbErrValid ? (stickyBitsNow & ~lastEvbErr) : stickyBitsNow;
					if(newStickyBits)
						__GEN_COUT_WARN__
						    << "EVB TX rewind diag at NEW sticky bit(s) 0x" << std::hex
						    << std::setw(4) << std::setfill('0') << newStickyBits
						    << " (0x9370 = 0x" << std::setw(8) << evbErr << std::dec
						    << std::setfill(' ')
						    << "): " << formatEVBTxRewindDiag(threadStruct->thisDTC_)
						    << "; iteration #" << ii << ", SubEvents received so far = "
						    << threadStruct->subeventsCount_ << ", "
						    << (threadStruct->evbTrafficStarted_
						            ? std::to_string(
						                  std::chrono::duration_cast<
						                      std::chrono::microseconds>(
						                      std::chrono::steady_clock::now() -
						                      threadStruct->evbTrafficStartTime_)
						                      .count() /
						                  1000.0) +
						                  " ms after traffic start"
						            : std::string("before traffic was seen"))
						    << __E__;
				}
				if(threadStruct->evbTrafficStarted_ &&
				   !threadStruct->evbStallAtStartValid_)
				{
					snapshotEVBStallCounters(threadStruct->thisDTC_,
					                         threadStruct->evbStallAtStart_,
					                         threadStruct->evbStallAtStartValid_);
					threadStruct->evbStallLastSnapshotTime_ =
					    std::chrono::steady_clock::now();
					__GEN_COUT_WARN__
					    << "EVB TX rewind diag at FIRST poll after traffic start: "
					    << formatEVBTxRewindDiag(threadStruct->thisDTC_)
					    << "; iteration #" << ii << ", SubEvents received so far = "
					    << threadStruct->subeventsCount_ << __E__;
				}
				else if(threadStruct->evbStallAtStartValid_ &&
				        !threadStruct->evbStallAtEndValid_ &&
				        std::chrono::steady_clock::now() -
				                threadStruct->evbStallLastSnapshotTime_ >
				            std::chrono::seconds(8))
				{
					// well inside the ~17 s wrap of the 32-bit counters
					accumulateEVBStallCounters(threadStruct->thisDTC_,
					                           threadStruct->evbStallAtStart_,
					                           threadStruct->evbStallAccumulated_);
					threadStruct->evbStallLastSnapshotTime_ =
					    std::chrono::steady_clock::now();
				}
				if(threadStruct->evbTrafficStarted_ &&
				   !threadStruct->evbStallAtEndValid_ &&
				   std::chrono::steady_clock::now() -
				           threadStruct->evbOffsetRowLastSnapshotTime_ >
				       std::chrono::seconds(5))
				{
					// send window offset row, every 5 s while data flows (28 values: about 84 register accesses)
					threadStruct->evbOffsetRowLastSnapshotTime_ =
					    std::chrono::steady_clock::now();
					try
					{
						std::vector<int32_t> offsetRow =
						    threadStruct->thisDTC_->ReadEVBStatsRow(
						        DTCLib::DTC_EVBStatsType_TravelTime);
						const double secondsSinceFirstData =
						    std::chrono::duration_cast<std::chrono::milliseconds>(
						        threadStruct->evbOffsetRowLastSnapshotTime_ -
						        threadStruct->evbTrafficStartTime_)
						        .count() /
						    1000.0;
						std::lock_guard<std::mutex> offsetRowLock(
						    threadStruct->evbOffsetRowLock_);
						threadStruct->evbOffsetRowSnapshots_.emplace_back(
						    secondsSinceFirstData, std::move(offsetRow));
						while(threadStruct->evbOffsetRowSnapshots_.size() >
						      threadStruct->evbOffsetRowSnapshotLimit_)
							threadStruct->evbOffsetRowSnapshots_.pop_front();
					}
					catch(const std::exception& e)
					{
						__GEN_COUT_WARN__
						    << "EVB offset row snapshot failed: " << e.what() << __E__;
					}
				}
				const auto check =
				    DTCLib::CheckEVBStatus(evbErr & ~threadStruct->evbStickyIgnoreMask_,
				                           threadStruct->evbTrafficStarted_,
				                           threadStruct->evbNumDestNodes_ > 1);
				const bool newErrors =
				    check.stickyErrors &&
				    (!lastEvbErrValid || (check.stickyErrors & ~lastEvbErr));
				const bool ddrLost = !check.ddrCalibrated &&
				                     (!lastEvbErrValid || (lastEvbErr & (1u << 25)));
				if(newErrors || ddrLost || check.missingFrontier != lastMissingFrontier ||
				   !lastEvbErrValid || evbErr != lastEvbErr || lastStatusReadFailed)
				{
					const auto report =
					    "EVB check at iteration #" + std::to_string(ii) +
					    ", SubEvents received so far = " +
					    std::to_string(threadStruct->subeventsCount_.load()) + "\n" +
					    DTCLib::FormatEVBStatusCheck(
					        evbErr,
					        threadStruct->thisDTC_->getDeviceUID(),
					        threadStruct->evbTrafficStarted_,
					        threadStruct->evbNumDestNodes_ > 1,
					        true,
					        threadStruct->evbStickyIgnoreMask_);
					// Keep draining DMA after marking the run invalid: stopping this reader
					// would create back-pressure and obscure the original failure.
					if(newErrors || ddrLost)
						__GEN_COUT_ERR__ << report;
					else if(check.missingFrontier && !lastMissingFrontier)
						__GEN_COUT_WARN__ << report;
					else
					{
						// Live back-pressure bits (16-23) flicker every poll under load and are
						// levels, so onset is never lost by not logging each flip (hw agent
						// 2026-09-24).  Log at Debug only when something other than 16-23
						// changed: sticky [15:0], frontier (24), DDR cal (25), foreign (26).
						// Pure live-bit churn goes to Trace.  A 300-pkt run at 1.7 us produced
						// ~50k of these lines per DTC before this change.
						constexpr uint32_t kLiveBits = 0x00FF0000u;  // bits 16-23
						const bool         liveOnly =
						    lastEvbErrValid && ((evbErr ^ lastEvbErr) & ~kLiveBits) == 0;
						std::stringstream was;
						if(lastEvbErrValid)
							was << "0x" << std::hex << std::setw(8) << std::setfill('0')
							    << lastEvbErr;
						else
							was << "first read";
						std::stringstream line;
						line << "EVB 0x9370 changed: 0x" << std::hex << std::setw(8)
						     << std::setfill('0') << evbErr << std::dec
						     << std::setfill(' ') << " (was " << was.str()
						     << ") at iteration #" << ii
						     << ", SubEvents received so far = "
						     << threadStruct->subeventsCount_;
						if(liveOnly)
							__GEN_COUTT__ << line.str() << __E__;
						else
							__GEN_COUT__ << line.str() << __E__;
						__GEN_COUTT__ << report;
					}
				}
				lastEvbErr           = evbErr;
				lastEvbErrValid      = true;
				lastMissingFrontier  = check.missingFrontier;
				lastStatusReadFailed = false;

				// first idle iteration after data: keep as the stall-onset sample;
				// any later data iteration re-arms
				if(!dataThisIteration)
				{
					if(!threadStruct->evbErrAtStallOnsetValid_)
					{
						threadStruct->evbErrAtStallOnset_     = evbErr;
						threadStruct->evbErrAtStallOnsetIter_ = ii;
						threadStruct->evbErrAtStallOnsetTime_ =
						    std::chrono::steady_clock::now();
						threadStruct->evbErrAtStallOnsetValid_ = true;
						if(threadStruct->evbStallAtStartValid_)
							snapshotEVBStallCounters(threadStruct->thisDTC_,
							                         threadStruct->evbStallAtEnd_,
							                         threadStruct->evbStallAtEndValid_);
					}
				}
				else
				{
					threadStruct->evbErrAtStallOnsetValid_ = false;
					threadStruct->evbStallAtEndValid_      = false;
				}
			}
			catch(const std::exception& e)
			{
				threadStruct->evbStatusReadFailed_ = true;
				if(!lastStatusReadFailed)
					__GEN_COUT_ERR__
					    << "EVB status check failed; run validity cannot be established: "
					    << e.what() << __E__;
				lastStatusReadFailed = true;
			}

			loopLap(threadStruct->evbLoopStatusPollNs_);

			std::vector<MergedDetachedEvent> merged;
			if(merging)  // also runs the pair-timeout scan when nothing arrived
				mergeDetachedEvents(threadStruct, events, events1, merged);

			if(merging ? merged.empty() : events.empty())
			{
				loopLap(threadStruct->evbLoopHandlingNs_);
				continue;
			}

			if(!merging)
				for(auto& eventPtr : events)
				{
					if(threadStruct->exitThread_)
					{
						__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
						break;
					}

					if(eventPtr->IsCorrupt())
					{
						__SS__ << "EVB event corruption detected at EWT="
						       << eventPtr->GetEventWindowTag()
						       << ". Aborting buffer test.";
						__SS_THROW__;
					}

					// EVB mode: each returned event is complete -- one subevent from each of the N
					// source DTCs -- so handle every subevent it carries.
					++(threadStruct->eventsCount_);
					for(auto& sub : eventPtr->GetSubEvents())
						handleDetachedSubevent(sub, threadStruct);
				}
			else
				handleMergedDetachedEvents(merged, threadStruct);

			// Progress line: at 300-pkt fragments every poll delivers one event, so "on any
			// change" printed one line per iteration (~47k lines per DTC per run).  Print
			// when the count crosses a 1000-subevent boundary, or every 2000 idle polls.
			{
				const uint64_t now = threadStruct->subeventsCount_;
				if(now / 1000 != lastCount / 1000 || (now == lastCount && ii % 2000 == 0))
				{
					__GEN_COUT__ << "EVB mode... iteration #" << ii
					             << ", SubEvents received so far = " << now << __E__;
					lastCount = now;
				}
			}
		}  // end EVB mode handling
		else if(!threadStruct->inSubeventMode_)  //treat as an Event
		{
			__GEN_COUTT__ << "get the data requested as events via ->GetData(...)"
			              << __E__;

			while((events = threadStruct->thisDTC_->GetData(
			           DTCLib::DTC_EventWindowTag(threadStruct->nextEventWindowTag_),
			           false /* EWT match */))
			          .size())
			{
				if(threadStruct->exitThread_)
				{
					__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
					break;
				}

				__GEN_COUTT__ << "Read iteration #" << ii++
				              << ": Events returned by the DTC: " << events.size()
				              << std::endl;
				if(events.empty())
					break;  //impossible!

				for(auto& eventPtr : events)
				{
					if(threadStruct->exitThread_)
					{
						__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
						break;
					}

					if(eventPtr == nullptr)
					{
						__GEN_COUT_ERR__ << "Error: Null pointer!" << std::endl;
						continue;
					}

					// get the event
					auto event = eventPtr.get();

					++(threadStruct->eventsCount_);

					// check the event tag window
					if(threadStruct->nextEventWindowTag_ !=
					   event->GetEventWindowTag().GetEventWindowTag(true))
					{
						++(threadStruct->mismatchedEventTagsCount_);
						std::stringstream ostr;
						ostr << "Mismatched event tag. Expected = "
						     << threadStruct->nextEventWindowTag_ << " (0x" << std::hex
						     << std::setw(4) << std::setfill('0')
						     << threadStruct->nextEventWindowTag_
						     << "), Received = " << std::dec
						     << event->GetEventWindowTag().GetEventWindowTag(true)
						     << " (0x" << std::hex << std::setw(4) << std::setfill('0')
						     << event->GetEventWindowTag().GetEventWindowTag(true) << ")";
						__GEN_COUTT__ << ostr.str();
						threadStruct->mismatchedEventTagJumps_.push_back(
						    std::make_pair<uint64_t, uint64_t>(
						        threadStruct->nextEventWindowTag_,
						        event->GetEventWindowTag().GetEventWindowTag(true)));
					}
					threadStruct->nextEventWindowTag_ =
					    event->GetEventWindowTag().GetEventWindowTag(true) +
					    1;  //increment for next

					// ostr << "Request event tag:\t" << "0x" << std::hex << std::setw(4) << std::setfill('0') << eventTag.GetEventWindowTag(true) + ii <<
					//	" (" << std::dec << eventTag.GetEventWindowTag(true) + ii << ")" << std::endl;
					// ostr << "Response event tag:\t" << "0x" << std::hex << std::setw(4) << std::setfill('0') << event->GetEventWindowTag().GetEventWindowTag(true) <<
					//	" (" << std::dec << event->GetEventWindowTag().GetEventWindowTag(true) << ")" << std::endl;

					// get the event and the relative sub events
					// DTCLib::DTC_EventHeader *eventHeader = event->GetHeader();
					std::vector<DTCLib::DTC_SubEvent> subevents = event->GetSubEvents();

					__GEN_COUTTV__(subevents.size());
					for(auto& subevent : subevents)
						handleDetachedSubevent(subevent, threadStruct);
				}

			}  //end primary event retrieval loop
			//if here, no more data in DMA buffer
			// Large events drain one per DMA buffer, so "on any change" printed one line per
			// event (200k lines in a 6x1000 run).  Print when the count crosses a 1000
			// boundary, or every 2000 idle polls with no change.
			{
				const uint64_t now = threadStruct->eventsCount_;
				if(now / 1000 != lastCount / 1000 || (now == lastCount && ii % 2000 == 0))
				{
					__GEN_COUT__
					    << "No more events found in DMA buffer... waiting... iteration #"
					    << ii << ", Events received so far = " << now << __E__;
					lastCount = now;
				}
			}
		}
		else if(0)  //Treat as Subevent
		{
			__GEN_COUTT__
			    << "get the data requested as subevents via ->GetSubEventData2(...)"
			    << " nextEventWindowTag=" << threadStruct->nextEventWindowTag_
			    << " iteration=" << ii
			    << " subeventsCount=" << threadStruct->subeventsCount_;

			while((subevents = threadStruct->thisDTC_->GetSubEventData(
			           DTCLib::DTC_EventWindowTag(threadStruct->nextEventWindowTag_),
			           false /* EWT match */))
			          .size())
			{
				if(threadStruct->exitThread_)
				{
					__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
					break;
				}

				__GEN_COUTT__ << "Read iteration #" << ii++
				              << ": SubEvents returned by the DTC: " << subevents.size()
				              << std::endl;

				if(subevents.empty())
					continue;  //impossible!

				for(auto& subeventPtr : subevents)
				{
					if(threadStruct->exitThread_)
					{
						__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
						break;
					}

					if(subeventPtr == nullptr)
					{
						__GEN_COUT_ERR__ << "Error: Subevent Null pointer!" << std::endl;
						continue;
					}

					// Print first and last 8 qwords of the returned subevent to confirm data is copied correctly
					if(TTEST(1))
					{
						const uint8_t* raw = reinterpret_cast<const uint8_t*>(
						    subeventPtr->GetRawBufferPointer());
						const size_t      rawBytes = subeventPtr->GetSubEventByteCount();
						std::stringstream fss, lss;
						fss << "GetSubEventData2 returned subevent rawBytes=" << rawBytes
						    << " first 8 qwords: ";
						for(int _i = 0; _i < 8 && (size_t)(_i * 8) < rawBytes; ++_i)
							fss << std::hex << std::setw(16) << std::setfill('0')
							    << *reinterpret_cast<const uint64_t*>(raw + _i * 8)
							    << " ";
						__GEN_COUTT__ << fss.str() << __E__;

						lss << "GetSubEventData2 returned subevent last 8 qwords: ";
						const size_t lastStart = (rawBytes >= 64) ? rawBytes - 64 : 0;
						for(size_t _i = lastStart; _i + 8 <= rawBytes; _i += 8)
							lss << std::hex << std::setw(16) << std::setfill('0')
							    << *reinterpret_cast<const uint64_t*>(raw + _i) << " ";
						__GEN_COUTT__ << lss.str() << __E__;
					}

					handleDetachedSubevent(*(subeventPtr.get()), threadStruct);
				}
				//threadStruct->thisDTC_->ReleaseBuffers(DTC_DMA_Engine_DAQ,subevents.size()); // This currently does not exist, but it would be most efficient to release here
			}  //end primary Sub Event loop
			//if here, no more data in DMA buffer
			{
				const uint64_t now = threadStruct->subeventsCount_;
				if(now / 1000 != lastCount / 1000 || (now == lastCount && ii % 2000 == 0))
				{
					__GEN_COUT__ << "No more subevents found in DMA buffer... waiting... "
					                "iteration #"
					             << ii << ", SubEvents received so far = " << now
					             << __E__;
					lastCount = now;
				}
			}
		}  // end Sub Event handling
		else  //extract Subevent as Events
		{
			__GEN_COUTT__ << "get the data requested as subevents via "
			                 "->GetSubEventDataAsEvents(...)"
			              << " nextEventWindowTag=" << threadStruct->nextEventWindowTag_
			              << " iteration=" << ii
			              << " subeventsCount=" << threadStruct->subeventsCount_;

			if(threadStruct->exitThread_)
			{
				__GEN_COUT_INFO__ << "exitThread received in Buffer Test" << __E__;
				break;
			}
			auto events = threadStruct->thisDTC_->GetSubEventDataAsEvents(
			    DTCLib::DTC_EventWindowTag(threadStruct->nextEventWindowTag_),
			    false /* EWT match */);

			const bool merging = threadStruct->mergeMode_ != DetachedMergeMode::Off &&
			                     threadStruct->otherDTC_;
			std::vector<std::shared_ptr<DTCLib::DTC_Event>> events1;
			if(merging)
				events1 = threadStruct->otherDTC_->GetSubEventDataAsEvents(
				    DTCLib::DTC_EventWindowTag(), false /* EWT match */);

			++ii;

			std::vector<MergedDetachedEvent> merged;
			if(merging)
				mergeDetachedEvents(threadStruct, events, events1, merged);

			if(merging ? merged.empty() : events.empty())
				continue;

			__GEN_COUTT__ << "Read iteration #" << ii
			              << ": Events returned by the DTC: " << events.size()
			              << std::endl;

			if(!merging)
				for(auto& eventPtr : events)
				{
					if(threadStruct->exitThread_)
					{
						__GEN_COUT__ << "exitThread received in Buffer Test" << __E__;
						break;
					}

					__GEN_COUTT__
					    << "Read iteration #" << ii
					    << ": EWT=" << eventPtr->GetEventWindowTag()
					    << ", w/Subevent count = " << eventPtr->GetSubEvents().size()
					    << std::endl;

					if(eventPtr->GetSubEvents().empty())
					{
						__SS__ << "Error: No subevents found in extracted event! EWT="
						       << eventPtr->GetEventWindowTag();
						__SS_THROW__;
					}

					handleDetachedSubevent(eventPtr->GetSubEvents().at(0), threadStruct);
				}  //end event extraction and subevent parsing loop
			else
				handleMergedDetachedEvents(merged, threadStruct);

			//if here, no more data in DMA buffer
			{
				const uint64_t now = threadStruct->subeventsCount_;
				if(now / 1000 != lastCount / 1000 || (now == lastCount && ii % 2000 == 0))
				{
					__GEN_COUT__ << "No more subevents found in DMA buffer... waiting... "
					                "iteration #"
					             << ii << ", SubEvents received so far = " << now
					             << __E__;
					lastCount = now;
				}
			}
		}  // end Sub Event as Event handling

		if(threadStruct->fp_)
			fflush(threadStruct->fp_);
		// usleep(100); //100 us sleep
		std::this_thread::yield();  //try to be nice to other threads
		++ii;
	}  //end primary loop -------

	if(threadStruct->fp_)
	{
		fclose(threadStruct->fp_);
		threadStruct->fp_ = nullptr;
	}

	if(threadStruct->inEVBMode_ && threadStruct->thisDTC_)
		__GEN_COUT_WARN__ << "EVB TX rewind diag at END of run: "
		                  << formatEVBTxRewindDiag(threadStruct->thisDTC_)
		                  << "; SubEvents received = " << threadStruct->subeventsCount_
		                  << __E__;

	__GEN_COUT_INFO__
	    << "Buffer test thread exited. "
	    << " Events received = " << threadStruct->eventsCount_
	    << ", SubEvents received = " << threadStruct->subeventsCount_
	    << (threadStruct->mergeMode_ != DetachedMergeMode::Off
	            ? ", Merged events = " +
	                  std::to_string(threadStruct->mergedEventsCount_.load()) +
	                  ", pending unpaired DTC_0/DTC_1 = " +
	                  std::to_string(threadStruct->pendingDTC0Count_.load()) + "/" +
	                  std::to_string(threadStruct->pendingDTC1Count_.load())
	            : std::string())
	    << __E__;
	threadStruct->running_ = false;

}  //end detachedBufferTestThread()
catch(...)
{
	__COUT_ERR__ << LOCAL_COUT_HDR << "Exception caught in detachedBufferTestThread()."
	             << __E__;
	threadStruct->running_ = false;

	if(threadStruct->inEVBMode_ && threadStruct->thisDTC_)
		__COUT__ << LOCAL_COUT_HDR
		         << "EVB TX rewind diag at END of run (exception exit): "
		         << formatEVBTxRewindDiag(threadStruct->thisDTC_)
		         << "; SubEvents received = " << threadStruct->subeventsCount_ << __E__;

	if(threadStruct->thisDTC_)
		threadStruct->thisDTC_->GetDevice()->spy(
		    DTC_DMA_Engine_DAQ,
		    3 /* for once */ | 8 /* for wide view */ | 16 /* for stack trace */);

	//close any open file
	if(threadStruct->fp_)
	{
		__COUT__ << LOCAL_COUT_HDR << "Closing open Buffer Test file on error." << __E__;
		fclose(threadStruct->fp_);
		threadStruct->fp_ = nullptr;
	}

	std::stringstream errSs;
	errSs << "Exception caught. Exiting detachedBufferTestThread()." << __E__;
	try
	{
		throw;
	}
	catch(const std::runtime_error& e)
	{
		errSs << "Error message: " << e.what() << __E__;
	}
	catch(const std::exception& e)
	{
		errSs << "Error message: " << e.what() << __E__;
	}
	catch(...)
	{
		errSs << "Unknown error." << __E__;
	}
	if(threadStruct->inEVBMode_ && threadStruct->evbErrAtStallOnsetValid_)
	{
		uint32_t   onset = threadStruct->evbErrAtStallOnset_;
		const auto ageMs =
		    std::chrono::duration_cast<std::chrono::milliseconds>(
		        std::chrono::steady_clock::now() - threadStruct->evbErrAtStallOnsetTime_)
		        .count();
		errSs << "EVB Error/Status (0x9370) at stall onset: 0x" << std::hex
		      << std::setw(8) << std::setfill('0') << onset << std::dec
		      << std::setfill(' ') << " (first idle iteration #"
		      << threadStruct->evbErrAtStallOnsetIter_ << " after last subevent, "
		      << ageMs << " ms before this abort)" << __E__;
		for(const auto& line : DTCLib::DecodeEVBErrorStatus(onset))
			errSs << "  " << line << __E__;
	}
	if(threadStruct->mergeMode_ != DetachedMergeMode::Off)
	{
		errSs << "Merge state at abort: merged events = "
		      << threadStruct->mergedEventsCount_
		      << ", pending unpaired DTC_0/DTC_1 = " << threadStruct->pendingDTC0Count_
		      << "/" << threadStruct->pendingDTC1Count_
		      << ", unmatched DTC_0/DTC_1 = " << threadStruct->unmatchedDTC0Count_ << "/"
		      << threadStruct->unmatchedDTC1Count_ << __E__;
		if(threadStruct->oldestPendingDTC0Tag_ != UINT64_MAX)
			errSs << "  oldest pending DTC_0 base tag = "
			      << threadStruct->oldestPendingDTC0Tag_ << __E__;
		if(threadStruct->oldestPendingDTC1Tag_ != UINT64_MAX)
			errSs << "  oldest pending DTC_1 base tag = "
			      << threadStruct->oldestPendingDTC1Tag_ << __E__;
		if(threadStruct->inEVBMode_ && threadStruct->otherDTC_)
		{
			try
			{
				const uint32_t err1 = readEVBBufferTestStatus(threadStruct->otherDTC_);
				errSs << "DTC_1 (" << threadStruct->otherDTCUID_
				      << ") EVB Error/Status (0x9370) at abort: 0x" << std::hex
				      << std::setw(8) << std::setfill('0') << err1 << std::dec
				      << std::setfill(' ') << __E__;
				for(const auto& line : DTCLib::DecodeEVBErrorStatus(err1))
					errSs << "  " << line << __E__;
			}
			catch(const std::exception& e)
			{
				errSs << "DTC_1 EVB status read failed: " << e.what() << __E__;
			}
		}
	}
	threadStruct->error_ += errSs.str();
	__COUT_ERR__ << LOCAL_COUT_HDR << errSs.str();
}  //end detachedBufferTestThread() exception handling

//========================================================================
void DTCFrontEndInterface::BufferTest_detached(__ARGS__)
{
	__FE_COUT__ << "Operation \"BufferTest_detached\"" << std::endl;

	// arguments
	std::string command = __GET_ARG_IN__(
	    "Command to 0/Status (to read counters, etc.), 1/Start, or 2/Halt (Default: "
	    "Status)",
	    std::string,
	    "Status");

	bool dataAreSubEvents =
	    __GET_ARG_IN__("Data are SubEvents (Default: true)", bool, true);
	// unsigned int numberOfEvents = __GET_ARG_IN__("Number of [Sub]Events (Default: 1)", uint32_t, 1);
	bool         activeMatch = __GET_ARG_IN__("Match Event Tags (Default: false)", bool);
	unsigned int timestampStart =
	    __GET_ARG_IN__("Starting Event Window Tag (Default: 0)", unsigned int);
	bool saveBinaryDataToFile =
	    __GET_ARG_IN__("Save Binary Data to File (Default: false)", bool);
	std::string saveBinaryDataFilename =
	    __GET_ARG_IN__("Save Binary Data Filename", std::string);
	bool saveSubeventHeadersToDataFile =
	    __GET_ARG_IN__("Save Subevent Header to Binary File (Default: false)", bool);
	// bool displayPayloadAtGUI = __GET_ARG_IN__("Display Payload at GUI (Default: true)", bool, true);
	unsigned int packetThresholdToSave = __GET_ARG_IN__(
	    "Payload Packet Threshold for Saving Event (Default: 0)", unsigned int);
	bool inEVBMode = __GET_ARG_IN__("EVB Mode (Default: false)", bool);
	checkROCEmulatorData_ =
	    __GET_ARG_IN__("Check ROC Emulator Data (Default: false)", bool, false);
	evbDrainOnly_ =
	    __GET_ARG_IN__("EVB Drain Only, no event assembly (Default: false)", bool, false);
	unsigned int mergeModeIn = __GET_ARG_IN__(
	    "Merge Mode (Default: 0 := Off, 1 := Merge DTC1 into DTC0 even/odd Events, "
	    "2 := Merge DTC1 into DTC0 matching Events)",
	    unsigned int,
	    0);

	__FE_COUTV__(command);
	__FE_COUTV__(dataAreSubEvents);
	__FE_COUTV__(activeMatch);
	__FE_COUTV__(timestampStart);
	__FE_COUTV__(saveBinaryDataToFile);
	__FE_COUTV__(saveBinaryDataFilename);
	__FE_COUTV__(saveSubeventHeadersToDataFile);
	__FE_COUTV__(packetThresholdToSave);
	__FE_COUTV__(inEVBMode);
	__FE_COUTV__(mergeModeIn);

	if(mergeModeIn > 2)
	{
		__FE_SS__ << "Invalid Merge Mode " << mergeModeIn
		          << "; valid values are 0 (Off), 1 (even/odd), 2 (matching)." << __E__;
		__FE_SS_THROW__;
	}
	const DetachedMergeMode mergeMode = static_cast<DetachedMergeMode>(mergeModeIn);
	const bool              merging   = mergeMode != DetachedMergeMode::Off;

	// print the result
	std::stringstream outSs;
	outSs << "Command: " << command << __E__;
	if(command == "1" || command == "Start")
	{
		__FE_COUT__ << "Detaching thread and reading data DMA-0 starting at event tag "
		            << timestampStart << " (0x" << std::hex << timestampStart << ")"
		            << __E__;

		if(!bufferTestThreadStruct_)  //initialize shared pointer for first time
			bufferTestThreadStruct_ =
			    std::make_shared<DTCFrontEndInterface::DetachedBufferTestThreadStruct>();

		if(bufferTestThreadStruct_->running_)
			outSs
			    << "Found buffer test thread already running, doing nothing. Please "
			       "'Halt' before restarting. Or run 'Status' to read the latest status."
			    << __E__;
		else
		{
			requireNoMergeReaderOnThisDTC();

			DTCFrontEndInterface* peer = nullptr;
			if(merging)
			{
				if(deviceIndex_ != 0)
				{
					__FE_SS__
					    << "Merge Mode runs only on the DTC_0 FE instance (device index "
					       "0); this FE is device index "
					    << deviceIndex_ << "." << __E__;
					__FE_SS_THROW__;
				}
				if(!dataAreSubEvents)
				{
					__FE_SS__
					    << "Merge Mode requires 'Data are SubEvents' = true: the Event "
					       "read path returns views into DMA memory that are released "
					       "on the next read, so a DTC_0 half could not wait for its "
					       "DTC_1 partner."
					    << __E__;
					__FE_SS_THROW__;
				}
				if(mergeMode == DetachedMergeMode::EvenOdd && !inEVBMode)
				{
					__FE_SS__
					    << "Merge Mode even/odd requires EVB Mode: only the 2-node EVB "
					       "routing gives DTC_0 the even tags and DTC_1 the odd tags."
					    << __E__;
					__FE_SS_THROW__;
				}
				std::string visible;
				peer = findPeerDTCFrontEnd(1, visible);
				if(!peer)
				{
					__FE_SS__ << "Merge Mode needs a DTC FE with device index 1 in this "
					             "FESupervisor; visible DTC FEs: "
					          << (visible.empty() ? "(none)" : visible) << __E__;
					__FE_SS_THROW__;
				}
				if(!peer->thisDTC_)
				{
					__FE_SS__ << "Merge Mode: peer FE '" << peer->getInterfaceUID()
					          << "' has no DTC handle." << __E__;
					__FE_SS_THROW__;
				}
				if(peer->bufferTestThreadStruct_ &&
				   peer->bufferTestThreadStruct_->running_)
				{
					__FE_SS__ << "Merge Mode: the Buffer Test thread of '"
					          << peer->getInterfaceUID()
					          << "' is running; Halt it there first (only DTC_0 reads in "
					             "Merge Mode)."
					          << __E__;
					__FE_SS_THROW__;
				}
			}

			if(inEVBMode)
			{
				const auto readiness =
				    requireEVBBufferTestReady(getDTC(), evbOperatorIgnoreMask_);
				__FE_COUT_INFO__ << readiness;
				if(merging)
				{
					const auto peerReadiness = requireEVBBufferTestReady(
					    peer->getDTC(), peer->evbOperatorIgnoreMask_);
					__FE_COUT_INFO__ << peerReadiness;

					const int numDest0 = getDTC()->ReadEVBNumberOfDestinationNodes();
					const int numDest1 =
					    peer->getDTC()->ReadEVBNumberOfDestinationNodes();
					const int slot0 =
					    getDTC()->ReadEVBLocalMACAddress() - getDTC()->ReadEVBStartNode();
					const int slot1 = peer->getDTC()->ReadEVBLocalMACAddress() -
					                  peer->getDTC()->ReadEVBStartNode();
					if(mergeMode == DetachedMergeMode::EvenOdd &&
					   (numDest0 != 2 || numDest1 != 2 || slot0 != 0 || slot1 != 1))
					{
						__FE_SS__
						    << "Merge Mode even/odd expects 2 destination nodes with "
						       "DTC_0 in slot 0 and DTC_1 in slot 1; found DTC_0: "
						    << numDest0 << " nodes, slot " << slot0
						    << "; DTC_1: " << numDest1 << " nodes, slot " << slot1 << "."
						    << __E__;
						__FE_SS_THROW__;
					}
					if(mergeMode == DetachedMergeMode::Matching &&
					   (numDest0 != 1 || numDest1 != 1))
					{
						__FE_SS__
						    << "Merge Mode matching in EVB Mode expects 1 destination "
						       "node on both DTCs (with 2 nodes the two DTCs receive "
						       "disjoint tags); found DTC_0: "
						    << numDest0 << ", DTC_1: " << numDest1 << "." << __E__;
						__FE_SS_THROW__;
					}
				}
			}
			__FE_COUT__ << "Launching detached Buffer Test thread..." << __E__;

			// start mutex scope
			{
				std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
				bufferTestThreadStruct_->inSubeventMode_        = dataAreSubEvents;
				bufferTestThreadStruct_->inEVBMode_             = inEVBMode;
				bufferTestThreadStruct_->evbOperatorIgnoreMask_ = evbOperatorIgnoreMask_;
				bufferTestThreadStruct_->checkROCEmulatorData_  = checkROCEmulatorData_;
				bufferTestThreadStruct_->evbDrainOnly_          = evbDrainOnly_;
				bufferTestThreadStruct_->evbOperatorIgnoreMask_ = evbOperatorIgnoreMask_;
				bufferTestThreadStruct_->checkROCEmulatorData_  = checkROCEmulatorData_;
				bufferTestThreadStruct_->evbDrainOnly_          = evbDrainOnly_;
				bufferTestThreadStruct_->evbNumDestNodes_ =
				    inEVBMode ? getDTC()->ReadEVBNumberOfDestinationNodes() : 1;
				bufferTestThreadStruct_->activeMatch_ = activeMatch;
				bufferTestThreadStruct_->expectedEventTag_ =
				    timestampStart + (inEVBMode ? (getDTC()->ReadEVBLocalMACAddress() -
				                                   getDTC()->ReadEVBStartNode())
				                                : 0);
				bufferTestThreadStruct_->saveBinaryData_         = saveBinaryDataToFile;
				bufferTestThreadStruct_->saveBinaryDataFilename_ = saveBinaryDataFilename;
				bufferTestThreadStruct_->saveSubeventHeadersToBinaryData_ =
				    saveSubeventHeadersToDataFile;
				bufferTestThreadStruct_->exitThread_         = false;
				bufferTestThreadStruct_->resetStartEventTag_ = false;
				bufferTestThreadStruct_->thisDTC_            = thisDTC_;
				// merge fields are always assigned: the struct is reused across Starts
				bufferTestThreadStruct_->mergeMode_ = mergeMode;
				bufferTestThreadStruct_->otherDTC_  = merging ? peer->thisDTC_ : nullptr;
				bufferTestThreadStruct_->otherDTCUID_ =
				    merging ? peer->getInterfaceUID() : "";
				bufferTestThreadStruct_->evbNumDestNodesOther_ =
				    (merging && inEVBMode)
				        ? peer->getDTC()->ReadEVBNumberOfDestinationNodes()
				        : 1;
				bufferTestThreadStruct_->pairTimeoutMs_ =
				    static_cast<uint32_t>(getDTC()->GetEVBEventTimeout().count());
				bufferTestThreadStruct_->running_ = true;
				bufferTestThreadStruct_->error_   = "";
			}
			std::thread(
			    [](std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
			           threadStruct) {
				    DTCFrontEndInterface::detachedBufferTestThread(threadStruct);
			    },
			    bufferTestThreadStruct_)
			    .detach();
			outSs << "Launched detached Buffer Test thread and reading data DMA-0 "
			         "starting at event tag "
			      << timestampStart << " (0x" << std::hex << timestampStart << ")"
			      << __E__;
		}
		sleep(1);
		outSs << "Reading status..." << __E__;
		outSs << (bufferTestThreadStruct_->inEVBMode_
		              ? DTCFrontEndInterface::getDetachedBufferTestEVBStatus(
		                    bufferTestThreadStruct_)
		              : DTCFrontEndInterface::getDetachedBufferTestStatus(
		                    bufferTestThreadStruct_));
	}
	else if(command == "0" || command == "Status")
	{
		__FE_COUT__ << "Reading thread status..." << __E__;
		outSs << "Reading thread status..." << __E__;

		if(!bufferTestThreadStruct_)  //initialize shared pointer for first time
			bufferTestThreadStruct_ =
			    std::make_shared<DTCFrontEndInterface::DetachedBufferTestThreadStruct>();

		outSs << (bufferTestThreadStruct_->inEVBMode_
		              ? DTCFrontEndInterface::getDetachedBufferTestEVBStatus(
		                    bufferTestThreadStruct_)
		              : DTCFrontEndInterface::getDetachedBufferTestStatus(
		                    bufferTestThreadStruct_));
	}
	else if(command == "2" || command == "Halt")
	{
		__FE_COUT__ << "Halting thread... " << __E__;

		if(!bufferTestThreadStruct_)  //initialize shared pointer for first time
			bufferTestThreadStruct_ =
			    std::make_shared<DTCFrontEndInterface::DetachedBufferTestThreadStruct>();

		// start mutex scope
		{
			std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
			bufferTestThreadStruct_->exitThread_ = true;
		}

		//check for thread to exit
		for(int i = 0; i < 10; ++i)
		{
			usleep(100 * 1000 /*100ms*/);  // sleep for exit time
			if(!bufferTestThreadStruct_->running_)
				break;
			__FE_COUT__ << "Waiting for thread to exit... #" << i << __E__;
		}

		if(bufferTestThreadStruct_->fp_)
		{
			__FE_COUT_WARN__ << "Buffer Test thread file was left open?! Closing..."
			                 << __E__;

			fclose(bufferTestThreadStruct_->fp_);
			bufferTestThreadStruct_->fp_ = nullptr;
		}

		if(!bufferTestThreadStruct_->running_)
			outSs << "Detached Buffer Test thread exited. " << __E__;
		else
			outSs << "Detached Buffer Test thread is stuck running. " << __E__;
		outSs << "Reading final status..." << __E__;
		try
		{
			outSs << (bufferTestThreadStruct_->inEVBMode_
			              ? DTCFrontEndInterface::getDetachedBufferTestEVBStatus(
			                    bufferTestThreadStruct_)
			              : DTCFrontEndInterface::getDetachedBufferTestStatus(
			                    bufferTestThreadStruct_));
		}
		catch(const std::runtime_error& e)
		{
			__FE_COUT_WARN__ << "Ignoring buffer status error during HALT: " << e.what()
			                 << __E__;
		}

		// merge mode: drop leftover halves and hand DTC_1 back; only once the thread is gone
		if(!bufferTestThreadStruct_->running_ &&
		   bufferTestThreadStruct_->mergeMode_ != DetachedMergeMode::Off)
		{
			{
				std::lock_guard<std::mutex> lock(bufferTestThreadStruct_->lock_);
				bufferTestThreadStruct_->pendingDTC0_.clear();
				bufferTestThreadStruct_->pendingDTC1_.clear();
				bufferTestThreadStruct_->pendingDTC0Count_     = 0;
				bufferTestThreadStruct_->pendingDTC1Count_     = 0;
				bufferTestThreadStruct_->oldestPendingDTC0Tag_ = UINT64_MAX;
				bufferTestThreadStruct_->oldestPendingDTC1Tag_ = UINT64_MAX;
			}
			if(bufferTestThreadStruct_->inEVBMode_ && bufferTestThreadStruct_->otherDTC_)
			{
				try
				{
					bufferTestThreadStruct_->otherDTC_->ResetEVBAssembly();
				}
				catch(...)
				{
				}
			}
			bufferTestThreadStruct_->otherDTC_ = nullptr;
		}
	}
	else
	{
		outSs << "Unrecognized command '" << command
		      << "' found. Valid commands are Start, Status, and Halt." << __E__;
	}
	// outSs << "Active Event Match: " << (activeMatch?"true":"false") << __E__;
	// // outSs << "Event Duration: " << cfoDelay << " = " << cfoDelay*25 << " ns" << __E__;
	// // outSs << "Reading back: " << (doNotReadBack?"false":"true") << __E__;
	// if(fp) outSs << "Binary data file saved at: " << filename << __E__;
	// outSs << ostr.str();

	if(bufferTestThreadStruct_ && bufferTestThreadStruct_->inEVBMode_)
	{
		try
		{
			outSs << getEVBWireParity();
		}
		catch(const std::exception& e)
		{
			outSs << "EVB Wire Parity: " << e.what() << __E__;
		}
	}

	if(TTEST(1))
		std::cout << "Untruncated output: \n"
		          << outSs.str() << __E__;  //for no truncation!

	__SET_ARG_OUT__("Result", outSs.str());
}  //end BufferTest_detached()

//========================================================================
void DTCFrontEndInterface::BufferTest(__ARGS__)
{
	__FE_COUT__ << "Operation \"buffer_test\"" << std::endl;

	// reset the dtc
	// DTCSoftReset();
	// configureHardwareDevMode();

	// // release of all the buffers
	// getDevice()->read_release(DTC_DMA_Engine_DAQ, 100);

	// stream to print the output
	std::stringstream ostr;
	ostr << std::endl;

	// arguments
	bool dataAreSubEvents =
	    __GET_ARG_IN__("Data are SubEvents (Default: true)", bool, true);
	unsigned int numberOfEvents =
	    __GET_ARG_IN__("Number of [Sub]Events (Default: 1)", uint32_t, 1);
	bool         activeMatch = __GET_ARG_IN__("Match Event Tags (Default: false)", bool);
	unsigned int timestampStart =
	    __GET_ARG_IN__("Starting Event Window Tag (Default: 0)", unsigned int);
	bool saveBinaryDataToFile =
	    __GET_ARG_IN__("Save Binary Data to File (Default: false)", bool);
	bool displayPayloadAtGUI =
	    __GET_ARG_IN__("Display Payload at GUI (Default: true)", bool, true);

	__FE_COUTV__(dataAreSubEvents);
	__FE_COUTV__(numberOfEvents);
	__FE_COUTV__(activeMatch);
	__FE_COUTV__(timestampStart);
	__FE_COUTV__(saveBinaryDataToFile);
	__FE_COUTV__(displayPayloadAtGUI);

	ostr << "Step 1 " << std::endl;

	// parameters
	// uint16_t debugPacketCount = 0;
	// uint32_t cfoDelay = __GET_ARG_IN__("eventDuration (Default := 400)", uint32_t, 400);	//400 -- delay in the frequency of the emulated CFO
	// bool doNotReadBack = __GET_ARG_IN__("doNotReadBack (bool)", bool);
	// uint32_t requestDelay = 0;
	// bool incrementTimestamp = true;		// this parameter is not working with emulated CFO
	// bool useCFOinDTCEmulator = !__GET_ARG_IN__("Software Generated Data Requests (bool)", bool);
	// bool stickyDebugType = true;
	// bool quiet = false;
	// bool asyncRR = false;
	// bool forceNoDebugMode = true;
	// bool doNotSendHeartbeats = __GET_ARG_IN__("Do Not Send Heartbeats (bool)", bool);
	// int requestsAhead = 0;
	// auto debugType = DTCLib::DTC_DebugType_SpecialSequence;	// enum (0)

	// // event window Tag used to bind the request to the response
	DTCLib::DTC_EventWindowTag eventTag =
	    DTCLib::DTC_EventWindowTag(static_cast<uint64_t>(timestampStart));

	// // create the emulated CFO instance
	// DTCLib::DTCSoftwareCFO* cfo = new DTCLib::DTCSoftwareCFO(getDTC(),
	//															useCFOinDTCEmulator,
	//															debugPacketCount,
	//															debugType,
	//															stickyDebugType,
	//															quiet,
	//															asyncRR,
	//															forceNoDebugMode);
	// // send the request for a range of events
	// cfo->SendRequestsForRange(numberOfEvents,
	//							eventTag,
	//							incrementTimestamp,
	//							cfoDelay,
	//							requestsAhead,
	//							16 /* heartbeatsAfter */,
	//							!doNotSendHeartbeats /* sendHeartbeats */);

	std::string filename = "/macroOutput_" + std::to_string(time(0)) + "_" +
	                       std::to_string(clock()) + ".bin";
	FILE*       fp       = nullptr;
	if(saveBinaryDataToFile)
	{
		filename = std::string(__ENV__("OTSDAQ_DATA")) + "/" + getInterfaceUID() + "_" +
		           filename;
		__FE_COUTV__(filename);
		fp = fopen(filename.c_str(), "wb");
		if(!fp)
		{
			__FE_SS__ << "Failed to open file to save macro output '" << filename
			          << "'..." << __E__;
			__FE_SS_THROW__;
		}
	}

	if(!dataAreSubEvents)  //treat as an Event
	{
		// get the data requested
		for(unsigned int ii = 0;  //!doNotReadBack &&
		    ii < numberOfEvents;
		    ++ii)
		{
			// get the data
			std::vector<std::unique_ptr<DTCLib::DTC_Event>> events =
			    getDTC()->GetData(eventTag + ii, activeMatch);
			ostr << "Read " << std::dec << ii
			     << ": Events returned by the DTC: " << events.size() << std::endl;
			if(!events.empty())
			{
				for(auto& eventPtr : events)
				{
					if(eventPtr == nullptr)
					{
						ostr << "Error: Null pointer!" << std::endl;
						continue;
					}

					// get the event
					auto event = eventPtr.get();

					// check the event tag window
					ostr << "Request event tag:\t"
					     << "0x" << std::hex << std::setw(4) << std::setfill('0')
					     << eventTag.GetEventWindowTag(true) + ii << " (" << std::dec
					     << eventTag.GetEventWindowTag(true) + ii << ")" << std::endl;
					ostr << "Response event tag:\t"
					     << "0x" << std::hex << std::setw(4) << std::setfill('0')
					     << event->GetEventWindowTag().GetEventWindowTag(true) << " ("
					     << std::dec << event->GetEventWindowTag().GetEventWindowTag(true)
					     << ")" << std::endl;

					// get the event and the relative sub events
					DTCLib::DTC_EventHeader*          eventHeader = event->GetHeader();
					std::vector<DTCLib::DTC_SubEvent> subevents   = event->GetSubEvents();

					// print the event header
					ostr << eventHeader->toJson() << std::endl
					     << "Subevents count: " << event->GetSubEventCount() << std::endl;

					// iterate over the subevents
					for(unsigned int i = 0; i < subevents.size(); ++i)
					{
						// print the subevents header
						DTCLib::DTC_SubEvent subevent = subevents[i];
						ostr << "Subevent [" << i << "]:" << std::endl;
						ostr << subevent.GetHeader()->toJson() << std::endl;

						// check if there is an error on the link
						if(subevent.GetHeader()->link0_status > 0)
						{
							ostr << "Error: " << std::endl;
							std::bitset<8> link0_status(
							    subevent.GetHeader()->link0_status);
							if(link0_status.test(0))
							{
								ostr << "ROC Timeout Error!" << std::endl;
							}
							if(link0_status.test(2))
							{
								ostr << "Packet sequence number Error!" << std::endl;
							}
							if(link0_status.test(3))
							{
								ostr << "CRC Error!" << std::endl;
							}
							if(link0_status.test(6))
							{
								ostr << "Fatal Error!" << std::endl;
							}

							continue;
						}

						// print the number of data blocks
						ostr << "Number of Data Block: " << subevent.GetDataBlockCount()
						     << std::endl;

						// iterate over the data blocks
						std::vector<DTCLib::DTC_DataBlock> dataBlocks =
						    subevent.GetDataBlocks();
						for(unsigned int j = 0; j < dataBlocks.size(); ++j)
						{
							ostr << "Data block [" << j << "]:" << std::endl;
							// print the data block header
							DTCLib::DTC_DataHeaderPacket* dataHeader =
							    dataBlocks[j].GetHeader().get();
							ostr << dataHeader->toJSON() << std::endl;

							// print the data block ROC fragment header raw data
							{
								auto dataPtr = reinterpret_cast<const uint8_t*>(
								    dataBlocks[j].GetRawBufferPointer());
								ostr << "Data header raw:" << std::endl;
								for(int l = 0; l < 16; l += 2)
								{
									if(fp)
										fwrite(&dataPtr[l - 16], sizeof(uint32_t), 1, fp);
									ostr << "\t0x" << std::hex << std::setw(8)
									     << std::setfill('0')
									     << *((uint32_t*)(&(dataPtr[l - 16])))
									     << std::endl;
								}
							}

							// print the data block payload raw data
							{
								auto dataPtr = reinterpret_cast<const uint8_t*>(
								    dataBlocks[j].GetData());
								if(displayPayloadAtGUI)
									ostr << "Data payload:" << std::endl;
								for(int l = 0; l < dataHeader->GetByteCount() - 16;
								    l += 2)
								{
									if(fp)
										fwrite(&dataPtr[l], sizeof(uint32_t), 1, fp);
									if(displayPayloadAtGUI)
										ostr << "\t0x" << std::hex << std::setw(8)
										     << std::setfill('0')
										     << *((uint32_t*)(&(dataPtr[l])))
										     << std::endl;
								}
							}
						}
					}
					ostr << std::endl << std::endl;
				}
			}
		}
	}
	else  //Treat as Subevent
	{
		uint32_t numberOfSubEvents         = numberOfEvents;
		uint32_t numberOfSubEventsReceived = 0;

		// get the data requested
		for(unsigned int ii = 0;  //!doNotReadBack &&
		    ii < numberOfSubEvents;
		    ++ii)
		{
			if(numberOfSubEventsReceived)
			{
				ostr << "Received requested number of SubEvents: " << std::dec
				     << numberOfSubEventsReceived << __E__;
				break;
			}

			// get the data
			std::vector<std::unique_ptr<DTCLib::DTC_SubEvent>> subevents =
			    getDTC()->GetSubEventData(eventTag + ii, activeMatch);
			numberOfSubEventsReceived += subevents.size();
			ostr << "Read " << std::dec << ii
			     << ": SubEvents returned by the DTC: " << subevents.size()
			     << ". Total received so far: " << numberOfSubEventsReceived << std::endl;
			if(subevents.empty())
				continue;

			for(auto& subeventPtr : subevents)
			{
				if(subeventPtr == nullptr)
				{
					ostr << "Error: Null pointer!" << std::endl;
					continue;
				}

				// get the subevent
				auto subevent = subeventPtr.get();

				// check the subevent tag window
				ostr << "Request subevent tag:\t"
				     << "0x" << std::hex << std::setw(4) << std::setfill('0')
				     << eventTag.GetEventWindowTag(true) + ii << " (" << std::dec
				     << eventTag.GetEventWindowTag(true) + ii << ")" << std::endl;
				ostr << "Response subevent tag:\t"
				     << "0x" << std::hex << std::setw(4) << std::setfill('0')
				     << subevent->GetEventWindowTag().GetEventWindowTag(true) << " ("
				     << std::dec << subevent->GetEventWindowTag().GetEventWindowTag(true)
				     << ")" << std::endl;

				// print the event header
				ostr << subevent->GetHeader()->toJson() << std::endl;

				// check if there is an error on the link
				if(subevent->GetHeader()->link0_status > 0)
				{
					ostr << "ROC-0 Error: " << std::endl;
					std::bitset<8> link0_status(subevent->GetHeader()->link0_status);
					if(link0_status.test(0))
					{
						ostr << "ROC Timeout Error!" << std::endl;
					}
					if(link0_status.test(2))
					{
						ostr << "Packet sequence number Error!" << std::endl;
					}
					if(link0_status.test(3))
					{
						ostr << "CRC Error!" << std::endl;
					}
					if(link0_status.test(6))
					{
						ostr << "Fatal Error!" << std::endl;
					}

					// continue;
				}

				if(subevent->GetHeader()->link1_status > 0)
				{
					ostr << "ROC-1 Error: " << std::endl;
					std::bitset<8> link1_status(subevent->GetHeader()->link1_status);
					if(link1_status.test(0))
					{
						ostr << "ROC Timeout Error!" << std::endl;
					}
					if(link1_status.test(2))
					{
						ostr << "Packet sequence number Error!" << std::endl;
					}
					if(link1_status.test(3))
					{
						ostr << "CRC Error!" << std::endl;
					}
					if(link1_status.test(6))
					{
						ostr << "Fatal Error!" << std::endl;
					}

					// continue;
				}

				if(subevent->GetHeader()->link2_status > 0)
				{
					ostr << "ROC-2 Error: " << std::endl;
					std::bitset<8> link2_status(subevent->GetHeader()->link2_status);
					if(link2_status.test(0))
					{
						ostr << "ROC Timeout Error!" << std::endl;
					}
					if(link2_status.test(2))
					{
						ostr << "Packet sequence number Error!" << std::endl;
					}
					if(link2_status.test(3))
					{
						ostr << "CRC Error!" << std::endl;
					}
					if(link2_status.test(6))
					{
						ostr << "Fatal Error!" << std::endl;
					}

					// continue;
				}

				// print the number of data blocks
				ostr << "Number of Data Block (ROC Fragments): "
				     << subevent->GetDataBlockCount() << std::endl;

				// iterate over the data blocks
				std::vector<DTCLib::DTC_DataBlock> dataBlocks = subevent->GetDataBlocks();
				for(unsigned int j = 0; j < dataBlocks.size(); ++j)
				{
					ostr << "Data block [" << j << "]:" << std::endl;
					// print the data block header
					DTCLib::DTC_DataHeaderPacket* dataHeader =
					    dataBlocks[j].GetHeader().get();
					ostr << dataHeader->toJSON() << std::endl;

					// print the data block ROC fragment header raw data
					{
						auto dataPtr = reinterpret_cast<const uint8_t*>(
						    dataBlocks[j].GetRawBufferPointer());
						ostr << "Data header raw:" << std::endl;
						for(int l = 0; l < 16; l += 4)
						{
							if(fp)
								fwrite(&dataPtr[l], sizeof(uint32_t), 1, fp);
							ostr << "\t0x" << std::hex << std::setw(8)
							     << std::setfill('0') << *((uint32_t*)(&(dataPtr[l])))
							     << std::endl;
						}
					}

					// print the data block payload raw data
					{
						auto dataPtr =
						    reinterpret_cast<const uint8_t*>(dataBlocks[j].GetData());
						if(displayPayloadAtGUI)
							ostr << "Data payload:" << std::endl;
						for(int l = 0; l < dataHeader->GetByteCount() - 16; l += 4)
						{
							if(fp)
								fwrite(&dataPtr[l], sizeof(uint32_t), 1, fp);
							if(displayPayloadAtGUI)
								ostr << "\t0x" << std::hex << std::setw(8)
								     << std::setfill('0') << *((uint32_t*)(&(dataPtr[l])))
								     << std::endl;
						}
					}

				}  //end Data Block ROC fragment loop

				ostr << std::endl << std::endl;
			}  //end Sub Event loop (should only be one Sub Event)
		}  //end primary Sub Event loop
	}  // end Sub Event handling

	if(fp)
		fclose(fp);  //close binary file

	// print the result
	std::stringstream outSs;
	outSs << "Number of events  requested: " + std::to_string(numberOfEvents)
	      << " from starting event tag " << timestampStart << __E__;
	outSs << "Active Event Match: " << (activeMatch ? "true" : "false") << __E__;
	// outSs << "Event Duration: " << cfoDelay << " = " << cfoDelay*25 << " ns" << __E__;
	// outSs << "Reading back: " << (doNotReadBack?"false":"true") << __E__;
	if(fp)
		outSs << "Binary data file saved at: " << filename << __E__;
	outSs << ostr.str();

	std::cout << "Untruncated output: \n" << outSs.str() << __E__;  //for no truncation!

	__SET_ARG_OUT__("Result", outSs.str());
	// delete cfo;
}  //end BufferTest()

//========================================================================
// TODO: print the packet with the correct event tag
void DTCFrontEndInterface::PatternTest(__ARGS__)
{
	__FE_COUT__ << "Operation \"buffer_test\"" << std::endl;

	// reset the dtc
	// DTCSoftReset();
	// configureHardwareDevMode();

	// // release of all the buffers
	// getDevice()->read_release(DTC_DMA_Engine_DAQ, 100);

	// stream to print the output
	std::stringstream ostr;
	ostr << std::endl;

	// arguments
	bool dataAreSubEvents =
	    __GET_ARG_IN__("Data are SubEvents (Default: true)", bool, true);
	unsigned int numberOfEvents =
	    __GET_ARG_IN__("Number of [Sub]Events (Default: 1)", uint32_t, 1);
	bool         activeMatch = __GET_ARG_IN__("Match Event Tags (Default: false)", bool);
	unsigned int timestampStart =
	    __GET_ARG_IN__("Starting Event Window Tag (Default: 0)", unsigned int);
	bool saveBinaryDataToFile =
	    __GET_ARG_IN__("Save Binary Data to File (Default: false)", bool);
	bool displayPayloadAtGUI =
	    __GET_ARG_IN__("Display Payload at GUI (Default: true)", bool, true);

	__FE_COUTV__(dataAreSubEvents);
	__FE_COUTV__(numberOfEvents);
	__FE_COUTV__(activeMatch);
	__FE_COUTV__(timestampStart);
	__FE_COUTV__(saveBinaryDataToFile);
	__FE_COUTV__(displayPayloadAtGUI);

	ostr << "Step 1 " << std::endl;

	// parameters
	// uint16_t debugPacketCount = 0;
	// uint32_t cfoDelay = __GET_ARG_IN__("eventDuration (Default := 400)", uint32_t, 400);	//400 -- delay in the frequency of the emulated CFO
	// bool doNotReadBack = __GET_ARG_IN__("doNotReadBack (bool)", bool);
	// uint32_t requestDelay = 0;
	// bool incrementTimestamp = true;		// this parameter is not working with emulated CFO
	// bool useCFOinDTCEmulator = !__GET_ARG_IN__("Software Generated Data Requests (bool)", bool);
	// bool stickyDebugType = true;
	// bool quiet = false;
	// bool asyncRR = false;
	// bool forceNoDebugMode = true;
	// bool doNotSendHeartbeats = __GET_ARG_IN__("Do Not Send Heartbeats (bool)", bool);
	// int requestsAhead = 0;
	// auto debugType = DTCLib::DTC_DebugType_SpecialSequence;	// enum (0)

	// // event window Tag used to bind the request to the response
	DTCLib::DTC_EventWindowTag eventTag =
	    DTCLib::DTC_EventWindowTag(static_cast<uint64_t>(timestampStart));

	// // create the emulated CFO instance
	// DTCLib::DTCSoftwareCFO* cfo = new DTCLib::DTCSoftwareCFO(getDTC(),
	//															useCFOinDTCEmulator,
	//															debugPacketCount,
	//															debugType,
	//															stickyDebugType,
	//															quiet,
	//															asyncRR,
	//															forceNoDebugMode);
	// // send the request for a range of events
	// cfo->SendRequestsForRange(numberOfEvents,
	//							eventTag,
	//							incrementTimestamp,
	//							cfoDelay,
	//							requestsAhead,
	//							16 /* heartbeatsAfter */,
	//							!doNotSendHeartbeats /* sendHeartbeats */);

	std::string filename = "/macroOutput_" + std::to_string(time(0)) + "_" +
	                       std::to_string(clock()) + "_pattern.bin";
	FILE*       fp       = nullptr;
	if(saveBinaryDataToFile)
	{
		filename = std::string(__ENV__("OTSDAQ_DATA")) + "/" + filename;
		__FE_COUTV__(filename);
		fp = fopen(filename.c_str(), "wb");
		if(!fp)
		{
			__FE_SS__ << "Failed to open file to save macro output '" << filename
			          << "'..." << __E__;
			__FE_SS_THROW__;
		}
	}

	int hit_in[64] = {1,  2,  3,  0,  0,  0,  7,  8,  9,  10, 11, 12, 13, 14, 15, 16,
	                  0,  20, 21, 22, 12, 13, 11, 12, 0,  0,  8,  4,  12, 11, 12, 13,
	                  16, 6,  3,  1,  12, 0,  16, 17, 18, 19, 12, 1,  12, 12, 11, 11,
	                  0,  0,  0,  0,  13, 14, 10, 13, 11, 14, 14, 15, 8,  9,  10, 32};

	if(!dataAreSubEvents)  //treat as an Event
	{
		// get the data requested
		for(unsigned int ii = 0;  //!doNotReadBack &&
		    ii < numberOfEvents;
		    ++ii)
		{
			// get the data
			std::vector<std::unique_ptr<DTCLib::DTC_Event>> events =
			    getDTC()->GetData(eventTag + ii, activeMatch);
			ostr << "Read " << ii << ": Events returned by the DTC: " << events.size()
			     << std::endl;
			if(!events.empty())
			{
				for(auto& eventPtr : events)
				{
					if(eventPtr == nullptr)
					{
						ostr << "Error: Null pointer!" << std::endl;
						continue;
					}

					// get the event
					auto event = eventPtr.get();

					// check the event tag window
					ostr << "Request event tag:\t"
					     << "0x" << std::hex << std::setw(4) << std::setfill('0')
					     << eventTag.GetEventWindowTag(true) + ii << " (" << std::dec
					     << eventTag.GetEventWindowTag(true) + ii << ")" << std::endl;
					ostr << "Response event tag:\t"
					     << "0x" << std::hex << std::setw(4) << std::setfill('0')
					     << event->GetEventWindowTag().GetEventWindowTag(true) << " ("
					     << std::dec << event->GetEventWindowTag().GetEventWindowTag(true)
					     << ")" << std::endl;

					// get the event and the relative sub events
					//DTCLib::DTC_EventHeader *eventHeader = event->GetHeader();
					std::vector<DTCLib::DTC_SubEvent> subevents = event->GetSubEvents();

					// print the event header
					//ostr << eventHeader->toJson() << std::endl
					//		<< "Subevents count: " << event->GetSubEventCount() << std::endl;

					// iterate over the subevents
					for(unsigned int i = 0; i < subevents.size(); ++i)
					{
						// print the subevents header
						DTCLib::DTC_SubEvent subevent = subevents[i];
						ostr << "Subevent [" << i << "]:" << std::endl;
						//ostr << subevent.GetHeader()->toJson() << std::endl;

						// check if there is an error on the link
						if(subevent.GetHeader()->link0_status > 0)
						{
							ostr << "Error: " << std::endl;
							std::bitset<8> link0_status(
							    subevent.GetHeader()->link0_status);
							if(link0_status.test(0))
							{
								ostr << "ROC Timeout Error!" << std::endl;
							}
							if(link0_status.test(2))
							{
								ostr << "Packet sequence number Error!" << std::endl;
							}
							if(link0_status.test(3))
							{
								ostr << "CRC Error!" << std::endl;
							}
							if(link0_status.test(6))
							{
								ostr << "Fatal Error!" << std::endl;
							}

							continue;
						}

						// print the number of data blocks
						ostr << "Number of Data Block: " << subevent.GetDataBlockCount()
						     << std::endl;

						// iterate over the data blocks
						std::vector<DTCLib::DTC_DataBlock> dataBlocks =
						    subevent.GetDataBlocks();
						for(unsigned int j = 0; j < dataBlocks.size(); ++j)
						{
							ostr << "Data block [" << j << "]:" << std::endl;
							// print the data block header
							DTCLib::DTC_DataHeaderPacket* dataHeader =
							    dataBlocks[j].GetHeader().get();
							//ostr << dataHeader->toJSON() << std::endl;

							// print the data block ROC fragment header raw data
							{
								auto dataPtr = reinterpret_cast<const uint8_t*>(
								    dataBlocks[j].GetRawBufferPointer());
								//ostr << "Data header raw:" << std::endl;
								for(int l = 0; l < 16; l += 2)
								{
									if(fp)
										fwrite(&dataPtr[l - 16], sizeof(uint32_t), 1, fp);
									//ostr << "\t0x" << std::hex << std::setw(8) << std::setfill('0') << *((uint32_t *)(&(dataPtr[l-16]))) << std::endl;
								}
							}

							// print the data block payload raw data
							{
								auto dataPtr = reinterpret_cast<const uint8_t*>(
								    dataBlocks[j].GetData());
								if(displayPayloadAtGUI)
									ostr << "Data payload:" << std::endl;
								for(int l = 0; l < dataHeader->GetByteCount() - 16;
								    l += 2)
								{
									if(fp)
										fwrite(&dataPtr[l], sizeof(uint32_t), 1, fp);
									if(displayPayloadAtGUI)
										ostr << "\t0x" << std::hex << std::setw(8)
										     << std::setfill('0')
										     << *((uint32_t*)(&(dataPtr[l])))
										     << std::endl;
								}
							}
						}
					}
					ostr << std::endl << std::endl;
				}
			}
		}
	}
	else  //Treat as Subevent
	{
		uint32_t numberOfSubEvents         = numberOfEvents;
		uint32_t numberOfSubEventsReceived = 0;

		uint32_t last_data = -1;

		// get the data requested
		for(unsigned int ii = 0;  //!doNotReadBack &&
		    ii < numberOfSubEvents;
		    ++ii)
		{
			// get the data
			std::vector<std::unique_ptr<DTCLib::DTC_SubEvent>> subevents =
			    getDTC()->GetSubEventData(eventTag + ii, activeMatch);
			numberOfSubEventsReceived += subevents.size();
			ostr << "Read " << ii
			     << ": SubEvents returned by the DTC: " << subevents.size()
			     << ". Total received so far: " << numberOfSubEventsReceived << std::endl;
			if(subevents.empty())
				continue;

			for(auto& subeventPtr : subevents)
			{
				if(subeventPtr == nullptr)
				{
					ostr << "Error: Null pointer!" << std::endl;
					continue;
				}

				// get the subevent
				auto subevent = subeventPtr.get();

				// check the subevent tag window
				//ostr << "Request subevent tag:\t" << "0x" << std::hex << std::setw(4) << std::setfill('0') << eventTag.GetEventWindowTag(true) + ii <<
				//" (" << std::dec << eventTag.GetEventWindowTag(true) + ii << ")" << std::endl;
				//ostr << "Response subevent tag:\t" << "0x" << std::hex << std::setw(4) << std::setfill('0') << subevent->GetEventWindowTag().GetEventWindowTag(true) <<
				//	" (" << std::dec << subevent->GetEventWindowTag().GetEventWindowTag(true) << ")" <<std::endl;

				// print the event header
				//ostr << subevent->GetHeader()->toJson() << std::endl;

				// check if there is an error on the link
				if(subevent->GetHeader()->link0_status > 0)
				{
					ostr << "ROC-0 Error: ";
					std::bitset<8> link0_status(subevent->GetHeader()->link0_status);
					if(link0_status.test(0))
					{
						ostr << "ROC Timeout Error!" << std::endl;
					}
					if(link0_status.test(2))
					{
						ostr << "Packet sequence number Error!" << std::endl;
					}
					if(link0_status.test(3))
					{
						ostr << "CRC Error!" << std::endl;
					}
					if(link0_status.test(6))
					{
						ostr << "Fatal Error!" << std::endl;
					}

					// continue;
				}

				if(subevent->GetHeader()->link1_status > 0 and 0)
				{
					ostr << "ROC-1 Error: ";
					std::bitset<8> link1_status(subevent->GetHeader()->link1_status);
					if(link1_status.test(0))
					{
						ostr << "ROC Timeout Error!" << std::endl;
					}
					if(link1_status.test(2))
					{
						ostr << "Packet sequence number Error!" << std::endl;
					}
					if(link1_status.test(3))
					{
						ostr << "CRC Error!" << std::endl;
					}
					if(link1_status.test(6))
					{
						ostr << "Fatal Error!" << std::endl;
					}

					// continue;
				}

				// print the number of data blocks
				//ostr << "Number of Data Block (ROC Fragments): " << subevent->GetDataBlockCount() << std::endl;

				// iterate over the data blocks
				std::vector<DTCLib::DTC_DataBlock> dataBlocks = subevent->GetDataBlocks();
				for(unsigned int j = 0; j < dataBlocks.size(); ++j)
				{
					//ostr << "Data block [" << j << "]:" << std::endl;
					// print the data block header
					DTCLib::DTC_DataHeaderPacket* dataHeader =
					    dataBlocks[j].GetHeader().get();
					//ostr << dataHeader->toJSON() << std::endl;

					// print the data block ROC fragment header raw data
					{
						auto dataPtr = reinterpret_cast<const uint8_t*>(
						    dataBlocks[j].GetRawBufferPointer());
						//ostr << "Data header raw:" << std::endl;
						for(int l = 0; l < 16; l += 4)
						{
							if(fp)
								fwrite(&dataPtr[l], sizeof(uint32_t), 1, fp);
							//ostr << "\t0x" << std::hex << std::setw(8) << std::setfill('0') << *((uint32_t *)(&(dataPtr[l]))) << std::endl;
						}
					}

					int payload_size = ((dataHeader->GetByteCount() - 16) / 4);
					//ostr << payload_size << std::endl;
					//ostr << hit_in[ii%64] * 8 << std::endl;
					if(j == 0 and payload_size != hit_in[ii % 64] * 8)
					{
						ostr << "##################################################"
						     << std::endl;
						ostr << "Wrong size of pattern at event " << ii << std::endl;
						ostr << "##################################################"
						     << std::endl;
					}

					// print the data block payload raw data
					{
						auto dataPtr =
						    reinterpret_cast<const uint8_t*>(dataBlocks[j].GetData());
						//if(displayPayloadAtGUI) ostr << "Data payload:" << std::endl;
						for(int l = 0; l < dataHeader->GetByteCount() - 16; l += 4)
						{
							uint32_t pdata = *((uint32_t*)(&(dataPtr[l])));
							//ostr << last_data << "   " << pdata << std::endl;

							if(j == 0 and pdata != last_data + 1)
							{
								ostr << "################################################"
								        "##"
								     << std::endl;
								ostr << "Wrong number in the pattern stream of event "
								     << ii << std::endl;
								ostr << "################################################"
								        "##"
								     << std::endl;

								last_data = 0;
								for(unsigned int i = 0; i <= ii % 64; i++)
								{
									last_data += (hit_in[i] * 8) - 1;
								}
							}
							else
							{
								last_data = pdata;
							}

							if(fp)
								fwrite(&dataPtr[l], sizeof(uint32_t), 1, fp);
							//if(displayPayloadAtGUI) ostr << "\t0x" << std::hex << std::setw(8) << std::setfill('0') << *((uint32_t *)(&(dataPtr[l]))) << std::endl;
						}
					}

				}  //end Data Block ROC fragment loop

				ostr << std::endl << std::endl;
			}  //end Sub Event loop (should only be one Sub Event)
		}  //end primary Sub Event loop
	}  // end Sub Event handling

	if(fp)
		fclose(fp);  //close binary file

	// print the result
	std::stringstream outSs;
	outSs << "Number of events  requested: " + std::to_string(numberOfEvents)
	      << " from starting event tag " << timestampStart << __E__;
	outSs << "Active Event Match: " << (activeMatch ? "true" : "false") << __E__;
	// outSs << "Event Duration: " << cfoDelay << " = " << cfoDelay*25 << " ns" << __E__;
	// outSs << "Reading back: " << (doNotReadBack?"false":"true") << __E__;
	if(fp)
		outSs << "Binary data file saved at: " << filename << __E__;
	outSs << ostr.str();

	std::cout << "Untruncated output: \n" << outSs.str() << __E__;  //for no truncation!

	__SET_ARG_OUT__("Result", outSs.str());
	// delete cfo;
}  //end PatternTest()

//========================================================================
void DTCFrontEndInterface::CFOEmulatorLoopbackTest(__ARGS__)
{
	__FE_COUT__ << "CFO Emulator Loopback Test run" << __E__;

	getDTC()->EnableCFOLoopback();
	getDTC()->RunCableDelayLoopbackTest();

	// std::stringstream outSs;
	// outSs << ;

	__SET_ARG_OUT__("Result", getDTC()->FormatCFOEmulationLoopbackDelayMeasure());

	//to get loopback value
	//uint32_t loopbackValue = getDTC()->ReadCFOEmulationLoopbackDelayMeasure();

}  //end CFOEmulatorLoopbackTest()

//========================================================================
void DTCFrontEndInterface::CFOEmulatorLoopbackTests(__ARGS__)
{
	__FE_COUT__ << "CFO Emulator Loopback Test runs" << __E__;
	const int  numberOfTests = __GET_ARG_IN__("numberOfTests", int);
	const bool writeFile =
	    __GET_ARG_IN__("Write ROOT file (Default := false)", bool, false);
	const std::string fileName = __GET_ARG_IN__(
	    "ROOT file name (Default := loopback.root)", std::string, "loopback.root");

	double delay_sum = 0.;
	double max_value(0), min_value(1.e10);
	// double results[numberOfTests], tests[numberOfTests];
	std::vector<double> results(numberOfTests), tests(numberOfTests);
	for(int itest = 0; itest < numberOfTests; ++itest)
	{
		getDTC()->EnableCFOLoopback();
		getDTC()->RunCableDelayLoopbackTest();
		// const DTCLib::RegisterFormatter loopbackValue = getDTC()->FormatCFOEmulationLoopbackDelayMeasure();
		// const uint32_t loopbackValue = (getDTC()->FormatCFOEmulationLoopbackDelayMeasure().value & (~(1 << 31))) * 5. / 8.;
		const double loopbackValue =
		    getDTC()->ReadCFOEmulationLoopbackDelayMeasure() * 5. / 8.;
		delay_sum += loopbackValue;
		if(max_value < loopbackValue)
			max_value = loopbackValue;
		if(min_value > loopbackValue)
			min_value = loopbackValue;

		// For plotting results
		tests[itest]   = itest;
		results[itest] = loopbackValue;
		printf("Test %3i: Result = %.2f\n", itest, results[itest]);
	}

	// Save distributions if requested
	if(writeFile)
	{
		TFile* f = new TFile(fileName.c_str(), "RECREATE");
		f->cd();
		const double xmin = (max_value > min_value)
		                        ? min_value - 0.05 * (max_value - min_value)
		                        : min_value * 0.99;
		const double xmax = (max_value > min_value)
		                        ? max_value + 0.05 * (max_value - min_value)
		                        : min_value * 1.01;
		TH1*         h_results =
		    new TH1F("hLoopbacks", "Loop-back time;loop-back [ns];", 100, xmin, xmax);
		for(int itest = 0; itest < numberOfTests; ++itest)
		{
			h_results->Fill(results[itest]);
		}
		TGraph* g = new TGraph(numberOfTests, tests.data(), results.data());
		g->SetTitle("Loop-back time;Test;Loop-back [ns]");
		g->SetName("gLoopbacks");
		g->SetLineWidth(2);
		g->SetLineColor(kRed);
		g->SetMarkerStyle(20);
		g->SetMarkerSize(0.8);
		g->SetMarkerColor(kRed);
		g->Write();
		h_results->Write();
		// f->Add(h_results);
		// f->Add(g);
		// f->Write();
		f->Close();
	}

	const double result = (numberOfTests > 0) ? delay_sum / numberOfTests : 0.;
	__SET_ARG_OUT__("Average", std::format("{:.2f} ns", result));
	__SET_ARG_OUT__("Maximum", std::format("{:.2f} ns", max_value));
	__SET_ARG_OUT__("Minimum", std::format("{:.2f} ns", min_value));

	// build Plotly histogram of delay measurements
	{
		std::stringstream plotlySs;
		plotlySs << R"({"data":[{"x":[)";
		for(int i = 0; i < numberOfTests; ++i)
		{
			if(i > 0)
				plotlySs << ",";
			plotlySs << results[i];
		}
		plotlySs << R"(],"type":"histogram","name":"Loopback Delay","opacity":0.75}])"
		         << R"(,"layout":{)"
		         << R"("title":{"text":"CFO Emulator Loopback Delay"},)"
		         << R"("xaxis":{"title":{"text":"Delay [ns]"}},)"
		         << R"("yaxis":{"title":{"text":"Count"}}}})";

		__SET_ARG_OUT__(PLOTLY_PLOT, plotlySs.str());
	}
}  //end CFOEmulatorLoopbackTests()

//========================================================================
void DTCFrontEndInterface::ManualLoopbackSetup(__ARGS__)
{
	bool setAsPassthrough = __GET_ARG_IN__("setAsPassthrough (Default := false)", bool);
	__COUTV__(setAsPassthrough);

	if(setAsPassthrough)
	{
		getDTC()->DisableCFOLoopback();
	}
	else
		getDTC()->EnableCFOLoopback();

	__SET_ARG_OUT__("Result", getDTC()->FormatDTCControl());

	//as of June 2026, do not target one ROC (all done at once)
	return;

	const int ROC_Link = __GET_ARG_IN__("ROC_Link", int);

	__COUTV__(ROC_Link);

	getDTC()->EnableLink(DTCLib::DTC_Link_CFO);
	getDTC()->DisableLink(DTCLib::DTC_Link_EVB);
	for(size_t i = 0; i < DTCLib::DTC_ROC_Links.size(); ++i)
		getDTC()->DisableLink(DTCLib::DTC_ROC_Links[i]);

	getDTC()->EnableLink(DTCLib::DTC_ROC_Links[ROC_Link]);
}  //end ManualLoopbackSetup()

//========================================================================
void DTCFrontEndInterface::ValidateDTCControlRegisters(__ARGS__)
{
	constexpr uint32_t control_address = 0x9100;
	int                errorCode(0), resultCode(0);
	uint32_t           writeData, readData;

	constexpr int timeout = 100;  // for reads/writes
	constexpr int nloops =
	    100;  // test each register 100 times to catch intermittent issues
	for(int iloop = 0; iloop < nloops; ++iloop)
	{
		for(int bit = 1; bit <= 32; ++bit)
		{
			const int real_bit = (bit == 32) ? 0 : bit;  // moved bit 0 to last

			// write the data
			writeData = (real_bit == 0) ? 0 : (1u << real_bit);  // do the hard reset last
			errorCode = getDevice()->write_register(control_address, timeout, writeData);
			if(errorCode != 0)
			{
				__FE_SS__ << "Error writing register 0x" << std::hex << std::setfill('0')
				          << std::setw(4) << control_address << " bit " << std::dec
				          << real_bit << ". Error code = " << errorCode;
				__SS_THROW__;
			}

			// test the data
			errorCode = getDevice()->read_register(control_address, timeout, &readData);
			if(errorCode != 0)
			{
				__FE_SS__ << "Error reading register 0x" << std::hex << std::setfill('0')
				          << std::setw(4) << control_address << " for bit " << std::dec
				          << real_bit << ". Error code = " << errorCode;
				__SS_THROW__;
			}
			resultCode = 0;
			if(real_bit == 25)
			{  // special bit: auto-clear, resets to 0
				if(readData != 0)
					resultCode = 1;
			}
			else if(real_bit == 31)
			{  // special bit: soft reset
				if(readData != 0)
					resultCode = 1;
			}
			else if(real_bit == 0)
			{   // special bit: hard reset
				// no clear value it should have
				// if(readData != 0x10008204) errorCode = 1;
			}
			else if(readData != writeData)
				resultCode = 1;

			if(resultCode != 0)
			{
				__FE_SS__ << "Error validating register 0x" << std::hex
				          << std::setfill('0') << std::setw(4) << control_address
				          << " write + read for bit " << std::dec << real_bit
				          << ". Write = " << writeData << " and read = " << readData;
				__SS_THROW__;
			}
		}  // end bit loop
	}  // end iloop loop

	// Test block writes/reads

	// set the test status
	__SET_ARG_OUT__("Status", std::string("success"));
}  //end ValidateDTCControlRegisters

//========================================================================
/// Dummy function
void DTCFrontEndInterface::HeaderFormatTest(__ARGS__)
{
	//Dummy function
	__COUT__ << "Start..." << __E__;
	std::string result = "";
	// sleep(15);
	{
		std::vector<frontEndMacroArg_t> argsOut;
		std::vector<frontEndMacroArg_t> argsIn;
		__SET_ARG_IN__("Target ROC (Default = -1 := all ROCs)", (unsigned int)1);

		__FE_COUTV__(StringMacros::vectorToString(argsIn));
		try
		{
			runFrontEndMacro(
			    "DTC_0",                         //const std::string& targetInterfaceID,
			    "ROC FEMacro - Get ROC Status",  //const std::string& feMacroName,
			    argsIn,  //const std::vector<FEVInterface::frontEndMacroArg_t>& inputArgs,
			    argsOut);  //std::vector<FEVInterface::frontEndMacroArg_t>& outputArgs) const;

			result += StringMacros::vectorToString(argsOut) + "\n\n";
		}
		catch(const std::exception& e)
		{
			result += e.what() + std::string("\n\n");
		}

		__FE_COUTV__(StringMacros::vectorToString(argsOut));
	}

	{
		std::vector<frontEndMacroArg_t> argsOut;
		std::vector<frontEndMacroArg_t> argsIn;
		__SET_ARG_IN__("Target ROC (Default = -1 := all ROCs)", (unsigned int)1);

		__FE_COUTV__(StringMacros::vectorToString(argsIn));
		try
		{
			runFrontEndMacro(
			    "DTC_1",                         //const std::string& targetInterfaceID,
			    "ROC FEMacro - Get ROC Status",  //const std::string& feMacroName,
			    argsIn,  //const std::vector<FEVInterface::frontEndMacroArg_t>& inputArgs,
			    argsOut);  //std::vector<FEVInterface::frontEndMacroArg_t>& outputArgs) const;

			result += StringMacros::vectorToString(argsOut) + "\n\n";
		}
		catch(const std::exception& e)
		{
			result += e.what() + std::string("\n\n");
		}

		__FE_COUTV__(StringMacros::vectorToString(argsOut));
	}

	{
		std::vector<frontEndMacroArg_t> argsOut;
		std::vector<frontEndMacroArg_t> argsIn;

		__FE_COUTV__(StringMacros::vectorToString(argsIn));
		try
		{
			runFrontEndMacro(
			    "DTC_1",                 //const std::string& targetInterfaceID,
			    "Get Firmware Version",  //const std::string& feMacroName,
			    argsIn,  //const std::vector<FEVInterface::frontEndMacroArg_t>& inputArgs,
			    argsOut);  //std::vector<FEVInterface::frontEndMacroArg_t>& outputArgs) const;

			result +=
			    StringMacros::decodeURIComponent(StringMacros::vectorToString(argsOut)) +
			    "\n\n";
		}
		catch(const std::exception& e)
		{
			result += e.what() + std::string("\n\n");
		}

		__FE_COUTV__(StringMacros::vectorToString(argsOut));
	}

	{
		std::vector<frontEndMacroArg_t> argsOut;
		std::vector<frontEndMacroArg_t> argsIn;
		__SET_ARG_IN__("rocLinkIndex", (unsigned int)1);
		__SET_ARG_IN__("address", (unsigned int)3);

		__FE_COUTV__(StringMacros::vectorToString(argsIn));
		try
		{
			runFrontEndMacro(
			    "DTC_1",     //const std::string& targetInterfaceID,
			    "ROC Read",  //const std::string& feMacroName,
			    argsIn,  //const std::vector<FEVInterface::frontEndMacroArg_t>& inputArgs,
			    argsOut);  //std::vector<FEVInterface::frontEndMacroArg_t>& outputArgs) const;

			result += StringMacros::vectorToString(argsOut) + "\n\n";
		}
		catch(const std::exception& e)
		{
			result += e.what() + std::string("\n\n");
		}

		__FE_COUTV__(StringMacros::vectorToString(argsOut));
	}

	__SET_ARG_OUT__("setRegister", result);
	__COUT__ << "End." << __E__;
}  //end HeaderFormatTest()

//========================================================================
void DTCFrontEndInterface::loopbackTest(int step)
{
	// TODO: read from configuration
	const int          ROCsPerDTC   = 6;
	const unsigned int DTCsPerChain = 8;  //getConfigurationManager()
	//->getNode("/Mu2eGlobalsTable/SyncDemoConfig/DTCsPerChain").getValue<unsigned int>();

	unsigned int n_steps = DTCsPerChain * ROCsPerDTC;  // 6 * 10 = 60

	//call virtual readStatus
	if(step == -1)
		step = getIterationIndex();  // get the current index

	// alternate with the CFO
	if((step % 2) != 0)
	{
		indicateIterationWork();
		__FE_COUT__ << "Step " << step << " is odd, letting the CFO have a turn" << __E__;
		return;
	}
	unsigned int loopback_step = step / 2;
	// end by restoring the status of the registers
	if(loopback_step >= n_steps)
	{
		__FE_COUT__ << "Loopback over!" << __E__;
		return;
	}

	// select the active DTC AND ROC
	int active_DTC = loopback_step / ROCsPerDTC;  // each DTC can have up to 6 ROCs
	int active_ROC = loopback_step % ROCsPerDTC;  // [0,5] possible link of the DTC

	__FE_COUT__ << "step " << loopback_step << ") active DTC: " << active_DTC
	            << " active ROC on link: " << active_ROC << __E__;

	// set up the DTC based on its position in the chain
	if(active_DTC == dtc_location_in_chain_)
	{
		// 0x9100 set bit 28 = 1
		__FE_COUT__ << "DTC" << active_DTC << "loopback mode ENABLE" << __E__;
		getDTC()->DisableCFOLoopback();
		// getDTC()->EnableCFOLoopback();
	}
	else
	{
		// 0x9100 set bit 28 = 0
		__FE_COUT__ << "active DTC = " << active_DTC
		            << " is NOT this DTC = " << dtc_location_in_chain_
		            << "... pass signal through" << __E__;
		getDTC()->EnableCFOLoopback();
		// getDTC()->DisableCFOLoopback();
	}
	// enable the links of the DTC
	DTCLib::DTC_Link_ID link = static_cast<DTCLib::DTC_Link_ID>(active_ROC);
	getDTC()->EnableReceiveCFOLink();
	getDTC()->EnableTransmitCFOLink();
	getDTC()->EnableLink(link,
	                     DTCLib::DTC_LinkEnableMode(true, true));  // enable Tx and Rx

	indicateIterationWork();
}  //end loopbackTest()

//========================================================================
/// Macro needed by OTS:
///
/// 1) Write directory of flash (file flash_map.txt)
/// 	a. Use action 9 using file entries
///
/// 2) Program_flash(image_index, filename,n times, verify)
///		0. Readback current SPI Flash directory index map
///		1. If map path given, verify they match, else if not given use existing map as address lookup
///		11. If map given and no match, then write given map, and verify again, then error if no match
/// 	a. Read file, calculate length in bytes
/// 	b. Erase flash calling action 3 (address from the flash_map.txt, length)
/// 	c. Poll register 128 until equal 0x8000
/// 	d. Start writing blocks in 1 KB size calling action 8 (address+ offset)
/// 	e. Poll register 128 until equal 0x8000
/// 	f. Check register 132 = 0x0 for errors, if errors repeat block write n times
/// 	g. Repeat from d until the end of the file
/// 	h. If verify read back the all flash sector using action 7, in blocks of 128 bytes
/// 	i. Check against the file
///
/// Note: COULD TAKE 1 HOUR (in May 2025 HEERC tests, takes about 15 minutes)
///
/// 3) start programming the fpga with action 4 (index)
///
/// 4) readback function (index, size in byte, output file name) reads the flash sector using action 7 and writes in the file
void DTCFrontEndInterface::ProgramROCs(__ARGS__)
{
	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all configured ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* all configured ROCs */);
	bool usingRocMask = false;
	if(rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5)
	{
		usingRocMask = true;
		__FE_COUT__ << "Using ROC Link Mask value: 0x" << std::hex
		            << (unsigned int)rocLinkIndexVal << std::dec << __E__;
	}

	DTCLib::DTC_Link_ID rocLinkIndex =
	    DTCLib::DTC_Link_ID(usingRocMask ? -1 : rocLinkIndexVal);
	__FE_COUT__ << "rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal << __E__;
	__FE_COUTV__(usingRocMask);
	__FE_COUTV__(rocLinkIndex);

	std::string mapPath =
	    __GET_ARG_IN__("Path to Directory map file (Default := do not use)", std::string);
	bool writeMap =
	    __GET_ARG_IN__("Write Directory map to SPI Flash (Default := false)", bool);
	bool    verifyMap  = __GET_ARG_IN__("Verify Directory map (Default := false)", bool);
	uint8_t imageIndex = __GET_ARG_IN__("Image Index (Default := 0)", uint8_t);
	std::string bitfilePath = __GET_ARG_IN__(
	    "Path to Bitfile (Default := do not write bitfile, only program from Image "
	    "Index)",
	    std::string);
	bool write  = __GET_ARG_IN__("Write Bitfile to SPI Flash (Default := false)", bool);
	bool verify = __GET_ARG_IN__("Verify with Bitfile Readback (Default := false)", bool);
	bool program = __GET_ARG_IN__("Do program from Image Index (Default := false)", bool);
	uint32_t debugForceSize =
	    __GET_ARG_IN__("For Debug, force Write size (Default := do not force)", uint32_t);

	__FE_COUTV__(mapPath);
	__FE_COUTV__(writeMap);
	__FE_COUTV__(verifyMap);
	__FE_COUTV__((int)imageIndex);
	__FE_COUTV__(bitfilePath);
	__FE_COUTV__(write);
	__FE_COUTV__(verify);
	__FE_COUTV__(program);
	__FE_COUTV__(debugForceSize);

	std::stringstream resultsSs;
	resultsSs << __E__;

	std::vector<std::string /* ROC UID */> targetROCs;
	for(auto& roc : rocs_)
	{
		if(usingRocMask)
			__FE_COUT__ << "0x" << std::hex << (1 << (int(roc.second->getLinkID()) * 4))
			            << " vs rocLinkIndexVal = 0x" << std::hex << rocLinkIndexVal
			            << __E__;

		if((!usingRocMask &&  //use ROC index
		    (rocLinkIndex == DTCLib::DTC_Link_ID::DTC_Link_ALL ||
		     roc.second->getLinkID() == rocLinkIndex)) ||
		   (usingRocMask &&  //use ROC mask
		    ((1 << (int(roc.second->getLinkID()) * 4)) & rocLinkIndexVal)))
		{
			targetROCs.push_back(roc.first);
			__FE_COUTV__(roc.first);
			__FE_COUTV__(roc.second->getLinkID());
		}
	}  //end target ROC search loop
	if(!targetROCs.size())
	{
		__FE_SS__ << "Fatal error - Target ROC or Mask '" << int(rocLinkIndexVal)
		          << " (0x" << std::hex << rocLinkIndexVal
		          << ")' not found in DTC's instantiated ROCs (make sure your ROC is "
		             "enabled)! Here is the list of "
		             "enabled ROC links: ";
		int i = 0;
		for(auto& roc : rocs_)
			ss << (i++ ? ", " : "") << roc.second->getLinkID();
		ss << __E__;
		__FE_SS_THROW__;
	}

	//handle directory map
	std::vector<uint32_t> mapWriteData;
	if(mapPath != "Default" && mapPath != "")
	{
		__FE_COUT_INFO__ << "SPI directory map load start: path='" << mapPath << "'"
		                 << " writeMap=" << writeMap << " verifyMap=" << verifyMap
		                 << " targetROCs=" << targetROCs.size() << __E__;
		__COUTV__(mapPath);

		char       line[100];
		std::FILE* fp = std::fopen(mapPath.c_str(), "r");
		if(!fp)
		{
			__FE_SS__ << "Could not open file at " << mapPath << ". Error: " << errno
			          << " - " << strerror(errno) << __E__;
			__FE_SS_THROW__;
		}

		//each line is 32-bit address
		while(fgets(line, 100, fp))
		{
			uint32_t value = std::stoi(line, nullptr, 16);
			__FE_COUT__ << value << " 0x" << std::hex << value << __E__;
			mapWriteData.push_back(value);
		}
		fclose(fp);

		__FE_COUT_INFO__ << "SPI directory map loaded: entries=" << mapWriteData.size()
		                 << __E__;
		__FE_COUTV__(StringMacros::vectorToString(mapWriteData));
		if(writeMap)
		{
			__FE_COUT_INFO__ << "SPI directory map write start: targetROCs="
			                 << targetROCs.size() << __E__;
			for(auto& roc : targetROCs)
			{
				__FE_COUT_INFO__ << "SPI directory map write ROC start: roc='" << roc
				                 << "' link=" << rocs_.at(roc)->getLinkID() << __E__;
				__FE_COUTV__(roc);
				__FE_COUTV__(rocs_.at(roc)->getLinkID());
				rocs_.at(roc)->writeSPIFlashDirectory(mapWriteData);
				__FE_COUT_INFO__ << "SPI directory map write ROC done: roc='" << roc
				                 << "' link=" << rocs_.at(roc)->getLinkID() << __E__;
			}  //end roc loop to write map
			__FE_COUT_INFO__ << "SPI directory map write done: targetROCs="
			                 << targetROCs.size() << __E__;
		}
		else
			__FE_COUT_INFO__ << "SPI directory map write skipped" << __E__;

		if(verifyMap)
		{
			__FE_COUT_INFO__ << "SPI directory map verify start: targetROCs="
			                 << targetROCs.size() << __E__;
			for(auto& roc : targetROCs)
			{
				__FE_COUT_INFO__ << "SPI directory map verify ROC start: roc='" << roc
				                 << "' link=" << rocs_.at(roc)->getLinkID() << __E__;
				__FE_COUTV__(roc);
				__FE_COUTV__(rocs_.at(roc)->getLinkID());

				std::vector<uint16_t> readData;
				rocs_.at(roc)->readSPIFlashBlock(readData,
				                                 0 /* directory map location */,
				                                 16 * 4 /* max map location */);

				size_t i = 0;
				for(; i < mapWriteData.size(); ++i)
				{
					if(readData[i * 2] != uint16_t(mapWriteData[i]) ||
					   readData[i * 2 + 1] != uint16_t(mapWriteData[i] >> 16))
					{
						__FE_SS__ << roc << " link=" << rocs_.at(roc)->getLinkID()
						          << ", Mismatch in Directory Map! Expected 0x "
						          << std::hex << std::setw(4) << std::setfill('0')
						          << uint16_t(mapWriteData[i]) << " "
						          << uint16_t(mapWriteData[i] >> 16) << " and read: 0x"
						          << std::hex << std::setw(4) << std::setfill('0')
						          << readData[i * 2] << " " << readData[i * 2 + 1]
						          << __E__;
						__FE_SS_THROW__;
					}
				}
				i *= 2;  //jumpt to 16-bit indices
				for(; i < 16 * 2; ++i)
					if(readData[i] != uint16_t(-1))
					{
						__FE_SS__ << roc << " link=" << rocs_.at(roc)->getLinkID()
						          << ", Mismatch in Directory Map! Expected no further "
						             "addresses (i.e., -1) and read: 0x"
						          << std::hex << std::setw(4) << std::setfill('0')
						          << readData[i];
						__FE_SS_THROW__;
					}

				__FE_COUT_INFO__ << "SPI directory map verify ROC done: roc='" << roc
				                 << "' link=" << rocs_.at(roc)->getLinkID() << __E__;
				resultsSs << roc << " link=" << rocs_.at(roc)->getLinkID()
				          << ", Directory map verified." << __E__;
			}  //end roc loop to verify map
			__FE_COUT_INFO__ << "SPI directory map verify done: targetROCs="
			                 << targetROCs.size() << __E__;
		}
	}  //end directory map handling

	if(imageIndex >= mapWriteData.size())
	{
		__FE_SS__ << "Illegal image index, must be less than Directory size: "
		          << imageIndex << " must be < " << mapWriteData.size() << __E__;
		__FE_SS_THROW__;
	}
	uint32_t startAddress = mapWriteData[imageIndex];

	__FE_COUT_INFO__ << "SPI start address selected: imageIndex=" << int(imageIndex)
	                 << " startAddress=0x" << std::hex << std::setw(8)
	                 << std::setfill('0') << startAddress << std::dec << __E__;

	std::string contents, fullpath;
	if(bitfilePath != "Default" && bitfilePath != "")
		fullpath = bitfilePath;

	if(fullpath != "")
	{
		__FE_COUT_INFO__ << "SPI bitfile load start: path='" << fullpath << "'" << __E__;
		__COUTV__(fullpath);

		std::FILE* fp = std::fopen(fullpath.c_str(), "rb");
		if(!fp)
		{
			__FE_SS__ << "Could not open file at " << fullpath << ". Error: " << errno
			          << " - " << strerror(errno) << __E__;
			__FE_SS_THROW__;
		}

		std::fseek(fp, 0, SEEK_END);
		contents.resize(std::ftell(fp));
		std::rewind(fp);
		std::fread(&contents[0], 1, contents.size(), fp);
		std::fclose(fp);

		__FE_COUTV__(contents.size());

		__FE_COUT_INFO__ << "SPI bitfile load done: bytes=" << contents.size() << __E__;
		resultsSs << "Loaded file '" << fullpath << "' of size=" << contents.size()
		          << __E__;
	}

	// b. Erase flash calling action 3 (address from the dlash_map.txt, length)

	if(debugForceSize && contents.size() > debugForceSize)
	{
		__FE_COUT__ << "Forcing size to " << debugForceSize << __E__;
		contents.resize(debugForceSize);  //force for debugging
	}

	// the write/verify flow packs contents as 16-bit words, so pad odd-length
	// bitfiles with 0xFF (erased-flash value) to avoid reading past the end
	if(contents.size() % 2)
	{
		__FE_COUT_INFO__ << "SPI bitfile byte count is odd (" << contents.size()
		                 << "), padding with 0xFF to 16-bit word boundary." << __E__;
		contents.push_back(char(0xFF));
	}

	__FE_COUT_INFO__ << "SPI programming request: bytes=" << contents.size()
	                 << " startAddress=0x" << std::hex << startAddress << std::dec
	                 << " write=" << write << " verify=" << verify
	                 << " program=" << program << " targetROCs=" << targetROCs.size()
	                 << __E__;

	setFEMacroPercentDone(0);

	//first launch erase
	if(write && contents.size())
	{
		__FE_COUT_INFO__ << "SPI erase start: bytes=" << contents.size()
		                 << " startAddress=0x" << std::hex << startAddress << std::dec
		                 << " targetROCs=" << targetROCs.size() << __E__;
		std::chrono::time_point<std::chrono::steady_clock> eraseStartTime =
		    std::chrono::steady_clock::now();
		std::map<std::string, bool> eraseLockHeld;
		try
		{
			for(auto& roc : targetROCs)
			{
				__FE_COUT_INFO__ << "SPI erase launch: roc='" << roc
				                 << "' link=" << rocs_.at(roc)->getLinkID() << __E__;
				rocs_.at(roc)->eraseSPIFlashBlock(
				    contents.size(), startAddress, false /* waitForDone */);
				eraseLockHeld[roc] = true;
			}

			// Poll all ROCs in parallel for command-accepted
			{
				std::map<std::string, bool> acceptedMap;
				size_t                      acceptPolls = 0;
				bool                        allAccepted;
				do
				{
					allAccepted = true;
					for(auto& roc : targetROCs)
					{
						if(acceptedMap[roc])
							continue;
						if(!rocs_.at(roc)->isActionDone())
						{
							acceptedMap[roc] = true;
							__FE_COUT_INFO__ << "SPI erase accepted: roc='" << roc
							                 << "' link=" << rocs_.at(roc)->getLinkID()
							                 << __E__;
						}
						else
							allAccepted = false;
					}
					if(!allAccepted && ++acceptPolls > 5 * 100 /* 5 seconds */)
					{
						__FE_SS__ << "SPI ERASE TIMEOUT: phase=command-accepted "
						             "timeout=5s, ROCs not accepted:";
						for(auto& roc : targetROCs)
							if(!acceptedMap[roc])
								ss << " '" << roc
								   << "' link=" << rocs_.at(roc)->getLinkID();
						ss << __E__;
						__FE_SS_THROW__;
					}
					else if(!allAccepted)
						usleep(1000 * 10 /* 10 ms */);
				} while(!allAccepted);
			}

			// Poll all ROCs in parallel for erase completion
			{
				std::map<std::string, bool> doneMap;
				size_t                      donePolls = 0;
				bool                        allDone;
				do
				{
					allDone = true;
					for(auto& roc : targetROCs)
					{
						if(doneMap[roc])
							continue;
						if(rocs_.at(roc)->isActionDone(nullptr,
						                               true /* releaseLockOnDone */))
						{
							doneMap[roc]       = true;
							eraseLockHeld[roc] = false;
							long long eraseMs =
							    std::chrono::duration_cast<std::chrono::milliseconds>(
							        std::chrono::steady_clock::now() - eraseStartTime)
							        .count();
							__FE_COUT_INFO__ << "SPI erase done: roc='" << roc
							                 << "' link=" << rocs_.at(roc)->getLinkID()
							                 << " elapsedMs=" << eraseMs << __E__;
						}
						else
							allDone = false;
					}
					if(!allDone && ++donePolls > 180 * 100 /* 180 seconds */)
					{
						__FE_SS__ << "SPI ERASE TIMEOUT: phase=complete timeout=180s, "
						             "ROCs not done:";
						for(auto& roc : targetROCs)
							if(!doneMap[roc])
								ss << " '" << roc
								   << "' link=" << rocs_.at(roc)->getLinkID();
						ss << __E__;
						__FE_SS_THROW__;
					}
					else if(!allDone)
						usleep(1000 * 10 /* 10 ms */);
				} while(!allDone);
			}
		}
		catch(...)
		{
			for(auto& rocLock : eraseLockHeld)
				if(rocLock.second)
				{
					__FE_COUT_WARN__ << "Force-clearing pending ROC action lock for '"
					                 << rocLock.first << "'" << __E__;
					rocs_.at(rocLock.first)->forceClearActionLock();
				}
			throw;
		}

		setFEMacroPercentDone(10);

		// d. Start writing blocks in 1 KB size calling action 8 (address+ offset)
		__FE_COUT_INFO__ << "SPI write start: bytes=" << contents.size()
		                 << " blockSize=1024 startAddress=0x" << std::hex << startAddress
		                 << std::dec << __E__;
		// return; //block writing bitfile

		std::chrono::time_point<std::chrono::steady_clock> transferStartTime =
		    std::chrono::steady_clock::now();

		for(size_t i = 0; i < contents.size(); i += 1024)
		{
			size_t writeSize = contents.size() - i;
			if(writeSize > 1024)
				writeSize = 1024;
			__FE_COUTT__ << "SPI write chunk start: offset=" << i << " size=" << writeSize
			             << " flashAddr=0x" << std::hex << (startAddress + i) << std::dec
			             << __E__;

			{
				std::vector<uint16_t> writeData;
				for(size_t j = 0; j < writeSize; j += 2)
				{
					writeData.push_back(uint16_t(contents[i + j]) & 0xFF);
					writeData.back() |= (contents[i + j + 1] << 8);
				}

				if(TTEST(32))
				{
					std::stringstream outss;
					for(auto& val : writeData)
						outss << std::hex << " 0x" << val;
					__FE_COUTV__(outss.str());
				}

				std::map<std::string, bool> writeLockHeld;
				try
				{
					// Launch write on all ROCs (non-blocking)
					for(auto& roc : targetROCs)
					{
						__FE_COUTT__ << "SPI write chunk launch: roc='" << roc
						             << "' link=" << rocs_.at(roc)->getLinkID()
						             << " offset=" << i << " size=" << writeSize
						             << " flashAddr=0x" << std::hex << (startAddress + i)
						             << std::dec << __E__;
						rocs_.at(roc)->writeSPIFlashBlock(
						    writeData, startAddress + i, false /* waitForDone */);
						writeLockHeld[roc] = true;
					}

					// Poll all ROCs in parallel for command-accepted
					{
						std::map<std::string, bool> acceptedMap;
						size_t                      acceptPolls = 0;
						bool                        allAccepted;
						do
						{
							allAccepted = true;
							for(auto& roc : targetROCs)
							{
								if(acceptedMap[roc])
									continue;
								if(!rocs_.at(roc)->isActionDone())
									acceptedMap[roc] = true;
								else
									allAccepted = false;
							}
							if(!allAccepted && ++acceptPolls > 5 * 100 /* 5 seconds */)
							{
								__FE_SS__ << "SPI WRITE TIMEOUT: phase=command-accepted "
								             "timeout=5s offset="
								          << i << ", ROCs not accepted:";
								for(auto& roc : targetROCs)
									if(!acceptedMap[roc])
										ss << " '" << roc
										   << "' link=" << rocs_.at(roc)->getLinkID();
								ss << __E__;
								__FE_SS_THROW__;
							}
							else if(!allAccepted)
								usleep(1000 * 10 /* 10 ms */);
						} while(!allAccepted);
					}

					// Poll all ROCs in parallel for write completion
					{
						std::map<std::string, bool>               doneMap;
						std::map<std::string, DTCLib::roc_data_t> statusMap;
						size_t                                    donePolls = 0;
						bool                                      allDone;
						do
						{
							allDone = true;
							for(auto& roc : targetROCs)
							{
								if(doneMap[roc])
									continue;
								DTCLib::roc_data_t readStatus = 0;
								if(rocs_.at(roc)->isActionDone(
								       &readStatus, true /* releaseLockOnDone */))
								{
									doneMap[roc]       = true;
									statusMap[roc]     = readStatus;
									writeLockHeld[roc] = false;
								}
								else
									allDone = false;
							}
							if(!allDone && ++donePolls > 5 * 100 /* 5 seconds */)
							{
								__FE_SS__ << "SPI WRITE TIMEOUT: phase=complete "
								             "timeout=5s offset="
								          << i << ", ROCs not done:";
								for(auto& roc : targetROCs)
									if(!doneMap[roc])
										ss << " '" << roc
										   << "' link=" << rocs_.at(roc)->getLinkID();
								ss << __E__;
								__FE_SS_THROW__;
							}
							else if(!allDone)
								usleep(1000 * 10 /* 10 ms */);
						} while(!allDone);

						for(auto& roc : targetROCs)
						{
							if(statusMap[roc])
							{
								__FE_SS__
								    << "At roc '" << roc
								    << "' link=" << rocs_.at(roc)->getLinkID()
								    << ", SPI local write verify failed at offset " << i
								    << " flashAddr=0x" << std::hex << (startAddress + i)
								    << " failMask=0x" << statusMap[roc]
								    << " (bit N flags 128-byte subblock N within this "
								       "1KB chunk)"
								    << std::dec << __E__;
								__FE_SS_THROW__;
							}
							__FE_COUTT__ << "SPI write chunk done: roc='" << roc
							             << "' link=" << rocs_.at(roc)->getLinkID()
							             << " offset=" << i << " size=" << writeSize
							             << " flashAddr=0x" << std::hex
							             << (startAddress + i) << std::dec << __E__;
						}
					}
				}
				catch(...)
				{
					for(auto& rocLock : writeLockHeld)
						if(rocLock.second)
						{
							__FE_COUT_WARN__
							    << "Force-clearing pending ROC action lock for '"
							    << rocLock.first << "'" << __E__;
							rocs_.at(rocLock.first)->forceClearActionLock();
						}
					throw;
				}
			}

			if(writeSize)
			{
				setFEMacroPercentDone(10 + 70 * (i + writeSize) / contents.size());
				size_t currentPercent = (i + writeSize) * 100 / contents.size();
				size_t prevPercent    = i > 0 ? (i * 100 / contents.size()) : 0;

				__FE_COUTT__ << "SPI write chunk #" << int(i / 1024)
				             << " done: offset=" << i << " size=" << writeSize
				             << " totalBytes=" << contents.size()
				             << " progress=" << currentPercent << "%" << __E__;

				// Log at INFO level every 10% so it is visible in the message viewer
				if(currentPercent / 10 != prevPercent / 10 ||
				   i + writeSize >= contents.size())
					__FE_COUT_INFO__ << "SPI write progress: " << currentPercent << "% "
					                 << "(" << (i + writeSize) << "/" << contents.size()
					                 << " bytes)" << __E__;
			}

			long long ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
			                   std::chrono::steady_clock::now() - transferStartTime)
			                   .count();
			if(ns > 1000)  //prevent divide by 0
			{
				__FE_COUTT__ << "SPI write elapsedMs=" << ns / 1000.0 / 1000.0
				             << " averageRateMBps="
				             << ((double)(i + writeSize)) / (ns / 1000.0) << __E__;
			}

			// if (i > 4000)
			// 	break; //debug, stop after first write
		}  //end write bitfile loop

		resultsSs << "Write of bitfile to address 0x" << std::hex << std::setw(8)
		          << std::setfill('0') << startAddress << __E__;
		long long writeMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		                        std::chrono::steady_clock::now() - transferStartTime)
		                        .count();
		__FE_COUT_INFO__ << "SPI write done: bytes=" << contents.size()
		                 << " elapsedMs=" << writeMs << __E__;
	}
	else
		__FE_COUT_INFO__ << "SPI erase/write skipped: write=" << write
		                 << " bytes=" << contents.size() << __E__;

	// return; //for debug

	// h. If verify read back the all flash sector using action 7, in blocks of 1016 bytes
	constexpr size_t VERIFY_CHUNK_SIZE = 1016;
	if(verify && contents.size())
	{
		setFEMacroPercentDone(80);
		__FE_COUT_INFO__ << "SPI verify start: bytes=" << contents.size()
		                 << " chunkSize=" << VERIFY_CHUNK_SIZE << " startAddress=0x"
		                 << std::hex << startAddress << std::dec << __E__;

		std::chrono::time_point<std::chrono::steady_clock> verifyStartTime =
		    std::chrono::steady_clock::now();
		size_t lastVerifyPercent = 0;

		for(size_t i = 0; i < contents.size(); i += VERIFY_CHUNK_SIZE)
		{
			size_t readSize = contents.size() - i;
			if(readSize > VERIFY_CHUNK_SIZE)
				readSize = VERIFY_CHUNK_SIZE;

			std::map<std::string, bool>                  readLockHeld;
			std::map<std::string, std::vector<uint16_t>> readDataByROC;

			try
			{
				// Launch read on all ROCs (non-blocking)
				for(auto& roc : targetROCs)
				{
					__FE_COUTT__ << "SPI verify chunk launch: roc='" << roc
					             << "' link=" << rocs_.at(roc)->getLinkID()
					             << " offset=" << i << " size=" << readSize
					             << " flashAddr=0x" << std::hex << (startAddress + i)
					             << std::dec << " totalBytes=" << contents.size()
					             << __E__;
					rocs_.at(roc)->launchSPIFlashBlockRead(startAddress + i, readSize);
					readLockHeld[roc] = true;
				}

				// Poll all ROCs in parallel for data-ready
				{
					std::map<std::string, bool> readyMap;
					size_t                      acceptPolls = 0;
					bool                        allReady;
					do
					{
						allReady = true;
						for(auto& roc : targetROCs)
						{
							if(readyMap[roc])
								continue;
							if(!rocs_.at(roc)->isActionDone())
							{
								readyMap[roc] = true;
							}
							else
							{
								size_t readCount = rocs_.at(roc)->readRegister(
								                       129 /*ACTION_READ_SIZE*/) &
								                   0x7ff;
								if(readCount == readSize / 2 + 4)
									readyMap[roc] = true;
								else
									allReady = false;
							}
						}
						if(!allReady && ++acceptPolls > 5 * 100 /* 5 seconds */)
						{
							__FE_SS__ << "SPI VERIFY TIMEOUT: phase=command-accepted "
							             "timeout=5s offset="
							          << i << ", ROCs not ready:";
							for(auto& roc : targetROCs)
								if(!readyMap[roc])
									ss << " '" << roc
									   << "' link=" << rocs_.at(roc)->getLinkID();
							ss << __E__;
							__FE_SS_THROW__;
						}
						else if(!allReady)
							usleep(1000 * 10 /* 10 ms */);
					} while(!allReady);
				}

				// Collect and verify from all ROCs
				for(auto& roc : targetROCs)
				{
					try
					{
						rocs_.at(roc)->collectSPIFlashBlockRead(readDataByROC[roc],
						                                        readSize);
						readLockHeld[roc] = false;
					}
					catch(...)
					{
						readLockHeld[roc] = false;
						throw;
					}

					__FE_COUTT__ << "SPI verify chunk done: roc='" << roc
					             << "' link=" << rocs_.at(roc)->getLinkID()
					             << " offset=" << i
					             << " readWords=" << readDataByROC[roc].size() << __E__;

					if(readDataByROC[roc].size() * 2 != readSize)
					{
						__FE_SS__ << "At roc '" << roc
						          << "' link=" << rocs_.at(roc)->getLinkID()
						          << ", SPI VERIFY CHUNK SIZE MISMATCH: offset=" << i
						          << " expectedBytes=" << readSize
						          << " readBytes=" << readDataByROC[roc].size() * 2
						          << __E__;
						__FE_SS_THROW__;
					}

					for(size_t j = 0; j < readSize; j += 2)
					{
						if(uint8_t(contents[i + j]) !=
						       uint8_t(readDataByROC[roc][j / 2]) ||
						   uint8_t(contents[i + j + 1]) !=
						       uint8_t(readDataByROC[roc][j / 2] >> 8))
						{
							auto doneAtMismatch = rocs_.at(roc)->readRegister(
							    128 /*ROC_ADDRESS_ACTION_DONE*/);
							auto countAtMismatch = rocs_.at(roc)->readRegister(
							    129 /*ROC_ADDRESS_ACTION_READ_SIZE*/);
							auto statusAtMismatch = rocs_.at(roc)->readRegister(
							    132 /*ROC_ADDRESS_ACTION_STATUS*/);

							__FE_SS__
							    << "SPI VERIFY MISMATCH: roc='" << roc
							    << "' link=" << rocs_.at(roc)->getLinkID()
							    << " offset=" << std::dec << (i + j) << " flashAddr=0x"
							    << std::hex << (startAddress + i + j)
							    << " chunkOffset=" << std::dec << i
							    << " chunkSize=" << readSize
							    << " totalBytes=" << contents.size()
							    << " verifyChunkSize=" << VERIFY_CHUNK_SIZE
							    << " expected=0x" << std::hex << std::setw(2)
							    << std::setfill('0')
							    << (uint16_t(contents[i + j + 1]) & 0xFF)
							    << (uint16_t(contents[i + j]) & 0xFF) << " got=0x"
							    << (uint16_t(readDataByROC[roc][j / 2] >> 8) & 0xFF)
							    << (uint16_t(readDataByROC[roc][j / 2]) & 0xFF)
							    << " reg128=0x" << doneAtMismatch << " reg129=0x"
							    << countAtMismatch << " reg132=0x" << statusAtMismatch;

							ss << ". Readback around mismatch (chunk word index, value):";
							size_t dumpStart = (j / 2 >= 4) ? (j / 2 - 4) : 0;
							size_t dumpEnd =
							    std::min(j / 2 + 5, readDataByROC[roc].size());
							for(size_t d = dumpStart; d < dumpEnd; ++d)
								ss << " [" << std::dec << d << "]=0x" << std::hex
								   << std::setw(4) << std::setfill('0')
								   << readDataByROC[roc][d];
							ss << __E__;

							__FE_SS_THROW__;
						}
					}
				}
			}
			catch(...)
			{
				for(auto& rocLock : readLockHeld)
					if(rocLock.second)
					{
						__FE_COUT_WARN__ << "Force-clearing pending ROC action lock for '"
						                 << rocLock.first << "'" << __E__;
						rocs_.at(rocLock.first)->forceClearActionLock();
					}
				throw;
			}

			size_t currentPercent = (i + readSize) * 100 / contents.size();
			if(currentPercent / 10 != lastVerifyPercent / 10 ||
			   i + readSize >= contents.size())
			{
				__FE_COUT_INFO__ << "SPI verify progress: all target ROCs "
				                 << currentPercent << "% (" << (i + readSize) << "/"
				                 << contents.size() << " bytes)" << __E__;
				lastVerifyPercent = currentPercent;
			}
		}

		long long verifyMs = std::chrono::duration_cast<std::chrono::milliseconds>(
		                         std::chrono::steady_clock::now() - verifyStartTime)
		                         .count();
		for(auto& roc : targetROCs)
		{
			__FE_COUT_INFO__ << "SPI verify done: roc='" << roc
			                 << "' link=" << rocs_.at(roc)->getLinkID()
			                 << " bytes=" << contents.size() << " elapsedMs=" << verifyMs
			                 << __E__;

			resultsSs << "At roc '" << roc << "' link=" << rocs_.at(roc)->getLinkID()
			          << ", SPI data verified." << __E__;
		}
	}  //end verify

	if(!program)
	{
		__SET_ARG_OUT__("Result", resultsSs.str());
		return;  //block programming
	}

	// 3) start programming the fpga with action 4 (index)
	//first launch program
	setFEMacroPercentDone(90);
	__FE_COUT__ << "Start programing from SPI..." << __E__;
	for(auto& roc : targetROCs)
	{
		__FE_COUTV__(roc);
		__FE_COUTV__(rocs_.at(roc)->getLinkID());
		rocs_.at(roc)->programFromSPIByAddress(startAddress, false /* waitForDone */);
	}  //end launch of ROC erase SPI block loop

	__FE_COUT__ << "Checking that program done..." << __E__;
	//then check for erase done
	{
		bool                                                 allDone = true;
		DTCLib::roc_data_t                                   readStatus;
		std::map<std::string /* ROC UIC */, bool /* done */> doneMap;
		std::map<std::string /* ROC UIC */, bool /* done */> lostConnectionMap;
		size_t                                               attempt = 0;
		do
		{
			allDone = true;
			for(auto& roc : targetROCs)
			{
				if(doneMap[roc])
					continue;  //skip those done

				try
				{
					doneMap[roc] = rocs_.at(roc)->isActionDone(
					    &readStatus, true /* releaseLockOnDone */);
					if(lostConnectionMap
					       [roc])  //if previously lost connection, consider it back!
					{
						__FE_COUT__ << "At roc '" << roc
						            << "' link=" << rocs_.at(roc)->getLinkID()
						            << ", back after connection lost! Marking done!"
						            << __E__;
						doneMap[roc] = true;
					}
				}
				catch(...)
				{
					__FE_COUT__
					    << "At roc '" << roc << "' link=" << rocs_.at(roc)->getLinkID()
					    << ", Caught exception... ignorning while FPGA down." << __E__;
					sleep(1);
					getDTC()->SoftReset();
					doneMap[roc]           = false;
					lostConnectionMap[roc] = true;  //mark connection lost
				}

				if(!doneMap[roc])
					allDone = false;
				else
				{
					if(readStatus)
					{
						__FE_SS__
						    << "At roc '" << roc
						    << "' link=" << rocs_.at(roc)->getLinkID()
						    << ", Non-zero status received after SPI program action: 0x"
						    << std::hex << readStatus << __E__;
						__FE_SS_THROW__;
					}
					__FE_COUT__ << roc << " link=" << rocs_.at(roc)->getLinkID()
					            << ", done with program from SPI action." << __E__;
					resultsSs << roc << " link=" << rocs_.at(roc)->getLinkID()
					          << ", done with program from SPI action." << __E__;
				}
			}  //end launch of ROC erase SPI block loop

			if(!allDone && ++attempt > 120 * 1 /* 1 mins */)
			{
				__FE_SS__ << "Timeout waiting for SPI flash program action! Check for "
				             "more info with ROC Read to 128."
				          << __E__;
				__FE_SS_THROW__;
			}
			else if(!allDone)
				usleep(1000 * 500 /* 500 ms */);
		} while(!allDone);
	}  //end check for program done

	setFEMacroPercentDone(100);
	__SET_ARG_OUT__("Result", resultsSs.str());
	__FE_COUT__ << "Done with all program actions!" << __E__;
}  //end ProgramROCs()

//==================================================================================================
// Adapters for RocFlashProgrammer.
// OtsRocPort: one ROC, through the same ROCCoreVInterface calls the ROC flash methods use (readRegister,
// writeBlock, readBlock -> DTC library ReadROCRegister / WriteROCBlock / ReadROCBlock).
// OtsDcsLock: the DTC library DCS transaction lock (mu2edev begin/end_dcs_transaction, library thread lock +
// driver M_IOC_DCS_LOCK), held around "idle check + command" and "reply read" only (a few ms).
namespace
{
class OtsDcsLock : public rocflash::DcsLock
{
  public:
	explicit OtsDcsLock(mu2edev* dev) : dev_(dev) {}
	void lock() override { dev_->begin_dcs_transaction(); }
	void unlock() override { dev_->end_dcs_transaction(); }

  private:
	mu2edev* dev_;
};

class OtsRocPort : public rocflash::RocPort
{
  public:
	// The ROC's action lock (ROCPolarFireCoreInterface::actionLock_, the one every ROC flash action takes
	// from command to reply) is held for the whole session, so no other action can send a command to this
	// ROC, or have its reply drained, while the session's DTC transaction lock is released between steps.
	// Throws if the ROC is busy with another action. Released in the destructor.
	OtsRocPort(const std::string& uid, ROCCoreVInterface* roc, DTCLib::DTC* dtc)
	    : roc_(roc), dtc_(dtc)
	{
		std::stringstream ss;
		ss << "ROC '" << uid << "' link " << roc->getLinkID();
		name_         = ss.str();
		polarFireRoc_ = dynamic_cast<ROCPolarFireCoreInterface*>(roc);
		if(polarFireRoc_)
		{
			if(!polarFireRoc_->actionLock_.try_lock())
				throw std::runtime_error(name_ +
				                         ": could not get the ROC action lock (is there "
				                         "an incomplete action?)");
			holdsActionLock_ = true;
		}
	}
	~OtsRocPort() override
	{
		if(holdsActionLock_)
			polarFireRoc_->actionLock_.unlock();
	}
	OtsRocPort(const OtsRocPort&)            = delete;
	OtsRocPort& operator=(const OtsRocPort&) = delete;
	std::string name() const override { return name_; }
	uint16_t    readRegister(uint16_t address) override
	{ return roc_->readRegister(address); }
	void writeBlock(const std::vector<uint16_t>& words, uint16_t address) override
	{
		std::vector<DTCLib::roc_data_t> w(words.begin(), words.end());
		roc_->writeBlock(w, address, false /* incrementAddress */);
	}
	// Block read through the DTC library directly, with a reply timeout: ROCCoreVInterface::readROCBlock
	// passes 0 ms, and a reply later than the library's fixed 2.5 ms wait is lost ("read 0 words" with two
	// DTCs busy on the same node, 2026-10-12) although the ROC has already sent it.
	void readBlock(std::vector<uint16_t>& words,
	               uint16_t               address,
	               uint16_t               count) override
	{
		std::vector<DTCLib::roc_data_t> r;
		dtc_->ReadROCBlock(r,
		                   roc_->getLinkID(),
		                   address,
		                   count,
		                   false /* incrementAddress */,
		                   200 /* ms */);
		words.assign(r.begin(), r.end());
	}

	// DTC side of this ROC's link: SERDES TX and RX reset of that link only (what "Reset ALL DTC Links" does
	// for every link), then a DTC SoftReset, then the CDR lock state for the log.
	// The SoftReset is needed (2026-10-22, caloDTC13, ROC firmware 1.10): the IAP drops the link,
	// the DTC latches "SERDES CDR lost lock" for that ROC and then rejects every DCS request to
	// it at once. Only a SoftReset clears the latch; the SERDES reset alone did not. ROC81/82
	// stayed "not answering" through 3 link resets and answered after the SoftReset of the next
	// Configure. The SoftReset acts on the whole DTC: here it runs only while the session waits
	// for ROCs after the IAP (no image transfer in flight, slow controls paused).
	bool resyncLink(std::string& info) override
	{
		dtc_->ResetSERDESTX(roc_->getLinkID());
		dtc_->ResetSERDESRX(roc_->getLinkID());
		dtc_->SoftReset();
		info = std::string("SERDES reset + DTC SoftReset, RX CDR ") +
		       (dtc_->ReadSERDESRXCDRLock(roc_->getLinkID()) ? "locked" : "NOT locked");
		return true;
	}

  private:
	ROCCoreVInterface*         roc_;
	DTCLib::DTC*               dtc_;
	std::string                name_;
	ROCPolarFireCoreInterface* polarFireRoc_    = nullptr;
	bool                       holdsActionLock_ = false;
};
}  // namespace

//==================================================================================================
// Program ROCs Safe (2026-10-15, after the loss of ~50 ROCs in the fibre flash of firmware 1.7):
// see RocFlashProgrammer.h for what is guaranteed.
void DTCFrontEndInterface::ProgramROCsSafe(__ARGS__)
{
	uint32_t rocLinkIndexVal = __GET_ARG_IN__(
	    "Target ROC or Mask (Default = -1 := all ROCs, or 0x111111 := all)",
	    uint32_t,
	    -1 /* ALL */);
	std::string imagePath = __GET_ARG_IN__("Path to SPI image file (.spi)", std::string);
	std::string sha256    = __GET_ARG_IN__(
	    "Expected SHA-256 of the SPI image (Default := read the .sha256 file next to the "
	    "image)",
	    std::string);
	uint32_t startAddress = __GET_ARG_IN__(
	    "SPI flash start address (Default := 0x1010000)", uint32_t, 0x1010000);
	bool writeImage = __GET_ARG_IN__(
	    "Write the image to the SPI flash (Default := true; false = only verify the "
	    "flash against the file)",
	    bool,
	    true);
	bool program = __GET_ARG_IN__(
	    "Program the FPGA after a verified upload (Default := false)", bool);
	uint16_t expectedVersion = __GET_ARG_IN__(
	    "Expected firmware version after programming, e.g. 0x0108 (Default := 0, do not "
	    "check)",
	    uint16_t,
	    0);
	unsigned int slowControlsQuietSeconds = __GET_ARG_IN__(
	    "Seconds to wait after pausing slow controls (Default := 5)", unsigned int, 5);

	// target ROCs: same selection as Program ROCs (link index 0-5, -1 all, or mask with 4 bits per link)
	const bool usingRocMask = rocLinkIndexVal != uint32_t(-1) && rocLinkIndexVal > 5;
	std::vector<std::string>                 targetUIDs;
	std::vector<std::unique_ptr<OtsRocPort>> ports;
	std::vector<rocflash::RocPort*>          portPtrs;
	for(auto& roc : rocs_)
	{
		int link = int(roc.second->getLinkID());
		if((!usingRocMask &&
		    (rocLinkIndexVal == uint32_t(-1) || uint32_t(link) == rocLinkIndexVal)) ||
		   (usingRocMask && ((1u << (link * 4)) & rocLinkIndexVal)))
		{
			targetUIDs.push_back(roc.first);
			try
			{
				ports.emplace_back(new OtsRocPort(roc.first, roc.second.get(), getDTC()));
			}
			catch(const std::exception& e)
			{
				__FE_SS__ << "Program ROCs Safe stopped before sending anything: "
				          << e.what() << __E__;
				__FE_SS_THROW__;
			}
			portPtrs.push_back(ports.back().get());
		}
	}
	if(portPtrs.empty())
	{
		__FE_SS__ << "Target ROC or Mask 0x" << std::hex << rocLinkIndexVal
		          << " matches no enabled ROC of this DTC." << __E__;
		__FE_SS_THROW__;
	}

	std::vector<uint8_t> image;
	{
		std::FILE* fp = std::fopen(imagePath.c_str(), "rb");
		if(!fp)
		{
			__FE_SS__ << "Could not open the SPI image '" << imagePath
			          << "': " << strerror(errno) << __E__;
			__FE_SS_THROW__;
		}
		uint8_t buf[65536];
		size_t  n;
		while((n = std::fread(buf, 1, sizeof buf, fp)) > 0)
			image.insert(image.end(), buf, buf + n);
		std::fclose(fp);
	}

	// checksum: given, or from the file archived with the image (<image>.sha256, first word)
	if(sha256.empty() || sha256 == "Default")
	{
		std::ifstream f(imagePath + ".sha256");
		if(!(f >> sha256))
		{
			__FE_SS__
			    << "No SHA-256 given and no '" << imagePath
			    << ".sha256' next to the image: refusing to flash an unchecked file."
			    << __E__;
			__FE_SS_THROW__;
		}
	}

	rocflash::Options opt;
	opt.writeImage        = writeImage;
	opt.startAddress      = startAddress;
	opt.expectedSha256    = sha256;
	opt.program           = program;
	opt.expectedFwVersion = expectedVersion;

	// Pause the slow controls workloop of this DTC (it also reads the channels of its ROCs) for the whole
	// flash: same flag as the generic FE macro "Slow Controls Pause/Resume". The workloop checks it at the
	// start of each cycle (every second), so a cycle already running is let finish before anything is sent.
	// The previous state is restored when the macro ends, also on an exception.
	struct SlowControlsPause
	{
		std::atomic<bool>& run;
		const bool         wasRunning;
		explicit SlowControlsPause(std::atomic<bool>& r) : run(r), wasRunning(r.load())
		{ run = false; }
		~SlowControlsPause() { run = wasRunning; }
	} slowControlsPause(slowControlsWorkLoopShouldRun_);
	if(slowControlsPause.wasRunning)
	{
		__FE_COUT_INFO__ << "Program ROCs Safe: slow controls paused, waiting "
		                 << slowControlsQuietSeconds << " s for the running cycle to end"
		                 << __E__;
		sleep(slowControlsQuietSeconds);
	}

	OtsDcsLock             dcsLock(getDevice());
	rocflash::FlashSession session(
	    portPtrs,
	    image,
	    opt,
	    [this](const std::string& s) {
		    __FE_COUT_INFO__ << "Program ROCs Safe: " << s << __E__;
	    },
	    [this](int percent) { setFEMacroPercentDone(percent); },
	    &dcsLock);

	std::stringstream resultsSs;
	bool              allOk = false;
	try
	{
		allOk = session.run();
	}
	catch(const std::exception& e)
	{
		__FE_SS__ << "Program ROCs Safe stopped before sending anything: " << e.what()
		          << __E__;
		__FE_SS_THROW__;
	}
	// After an IAP: clear the DCS errors the DTC latched while the links were down, before slow
	// controls resume (2026-10-22: without it every slow-controls read of ROCs already back with
	// the new firmware failed with "SERDES CDR lost lock" until the next Configure).
	if(program)
	{
		getDTC()->SoftReset();
		__FE_COUT_INFO__ << "Program ROCs Safe: DTC SoftReset after the IAP "
		                    "(clears latched DCS link errors)"
		                 << __E__;
	}
	resultsSs << (allOk ? "ALL OK" : "SOME ROCs FAILED (not programmed unless stated)")
	          << "\n"
	          << session.summary();
	__FE_COUT_INFO__ << resultsSs.str() << __E__;
	if(!allOk)
	{
		__FE_SS__ << "Program ROCs Safe: " << resultsSs.str() << __E__;
		__FE_SS_THROW__;
	}
	__SET_ARG_OUT__("Result", resultsSs.str());
}  //end ProgramROCsSafe()

// DEFINE_OTS_INTERFACE(DTCFrontEndInterface)
