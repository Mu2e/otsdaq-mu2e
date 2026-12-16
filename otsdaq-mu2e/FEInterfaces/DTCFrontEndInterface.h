#ifndef _ots_DTCFrontEndInterface_h_
#define _ots_DTCFrontEndInterface_h_

#include <array>
#include <atomic>
#include <deque>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <string>
#include "dtcInterfaceLib/DTC.h"
#include "dtcInterfaceLib/DTCSoftwareCFO.h"
#include "mu2e_driver/mu2e_mmap_ioctl.h"  // m_ioc_cmd_t, m_ioc_reg_access_t, dtc_address_t, dtc_data_t
#include "otsdaq-mu2e/CFOandDTCCore/CFOandDTCCoreVInterface.h"
#include "otsdaq-mu2e/ROCCore/ROCCoreVInterface.h"

namespace ots
{

class DTCFrontEndInterface : public CFOandDTCCoreVInterface
{
  public:
	DTCFrontEndInterface(const std::string&       interfaceUID,
	                     const ConfigurationTree& theXDAQContextConfigTree,
	                     const std::string&       interfaceConfigurationPath);
	virtual ~DTCFrontEndInterface(void);
	void setParentPointers(CoreSupervisorBase*   supervisor,
	                       FEVInterfacesManager* manager) override;

	void DTCInstantiate();

	// specialized ROC handling slow controls
	//----------------
	virtual void                   configureSlowControls(void) override;
	virtual void                   resetSlowControlsChannelIterator(void) override;
	virtual FESlowControlsChannel* getNextSlowControlsChannel(void) override;
	virtual unsigned int           getSlowControlsChannelCount(void) override;

  public:
	// state machine
	//----------------
	void         configure(void) override;
	void         halt(void) override;
	void         pause(void) override;
	void         resume(void) override;
	void         start(std::string runNumber) override;
	void         stop(void) override;
	bool         running(void) override;
	unsigned int getMinReadyForEventGenerationStartIteration(void) const override;
	unsigned int getMaxReadyForEventGenerationStopIteration(void) const override;

	// emulator handlers
	//----------------
	void emulatorConfigure(void);

	// hardware access
	//----------------
	virtual mu2edev* getDevice(void) override
	{
		if(!thisDTC_)
		{
			__SS__ << "thisDTC_ pointer has not been initialized! "
			       << StringMacros::stackTrace();
			__SS_THROW__;
		}
		return thisDTC_->GetDevice();
	};
	virtual CFOandDTC_Registers* getCFOandDTCRegisters(void) override
	{
		if(!thisDTC_)
		{
			__SS__ << "thisDTC_ pointer has not been initialized! "
			       << StringMacros::stackTrace();
			__SS_THROW__;
		}
		return thisDTC_;
	};

	/// DTC firmware identity (CFOandDTCCoreVInterface) plus DTC ID, link enables and the
	/// firmware version of each ROC read at Configure, recorded with each run
	virtual std::string getRunConditions(void) override;

	inline DTCLib::DTC* getDTC(void)
	{
		if(!thisDTC_)
		{
			__SS__ << "thisDTC_ pointer has not been initialized! "
			       << StringMacros::stackTrace();
			__SS_THROW__;
		}
		return thisDTC_;
	};

	// DTC specific items
	//----------------
	void configureHardwareDevMode(void);
	void configureEventBuildingMode(int step = -1);
	void configureLoopbackMode(int step = -1);
	void configureForTimingChain(int step = -1);
	void configureCommon(void);

	void loopbackTest(int step = -1);

	DTCLib::DTC* thisDTC_;

	// Buffer Test merge modes: the DTC_0 FE reads DTC_1's DMA through a borrowed
	// handle and joins each pair of halves into one DTC_Event (final-topology emulation).
	enum class DetachedMergeMode : uint8_t
	{
		Off      = 0,
		EvenOdd  = 1,  // DTC_1 tag T+1 pairs with DTC_0 tag T (2-node EVB routing)
		Matching = 2,  // DTC_1 tag T pairs with DTC_0 tag T
	};
	static const char* detachedMergeModeName(DetachedMergeMode m);

	struct MergedDetachedEvent
	{
		std::shared_ptr<DTCLib::DTC_Event> event;                 // self-contained copy
		size_t                             numSubeventsFromDTC0;  // subevents [0,n0) came from DTC_0
		uint64_t                           baseTag;               // == DTC_0 tag
	};

	struct DetachedBufferTestThreadStruct
	{
		std::mutex        lock_;
		std::atomic<bool> running_            = false;
		std::atomic<bool> exitThread_         = false;
		std::atomic<bool> resetStartEventTag_ = false;
		std::atomic<bool> releaseAllComplete_ =
		    false;  ///< Set true by the detached buffer-test thread immediately after its ReleaseAllBuffers() returns; consumers (e.g. SetCFOEmulatorFixedWidthEmulation) wait on this before enabling CFO emulation so emulation does not start while the driver is still draining DMA buffers.

		DTCLib::DTC* thisDTC_;

		bool    inSubeventMode_  = false;
		bool    inEVBMode_       = false;
		uint8_t evbNumDestNodes_ = 1;
		// source key = (sourceGroup << 8) | source_dtc_id; group 1 = subevent arrived via the
		// DTC_1 half of a merged event.  Non-merge runs use group 0 only (key == source_dtc_id).
		std::set<uint16_t>
		     evbSourcesSeenForTag_;  // source keys that have delivered the current expected tag
		bool evbTagSynced_ =
		    false;  // EVB mode: expected tag has been synced to the first subevent seen after (re)start
		std::map<uint16_t /*source key*/, std::vector<uint64_t>>
		    evbRocFragmentsBySource_;  // ROC fragment counts per source, per link
		std::map<uint16_t /*source key*/, std::vector<uint64_t>>
		    evbRocPayloadBytesBySource_;  // ROC payload bytes per source, per link

		// ---- merge modes ----
		DetachedMergeMode mergeMode_ = DetachedMergeMode::Off;
		DTCLib::DTC*      otherDTC_ =
		    nullptr;  // DTC_1 FE's thisDTC_, borrowed; never deleted here
		std::string otherDTCUID_;
		uint8_t     evbNumDestNodesOther_ = 1;
		uint32_t    pairTimeoutMs_        = 2000;  // from thisDTC_->GetEVBEventTimeout() at Start
		size_t      pairMaxPending_       = 1024;
		struct PendingHalf
		{
			std::shared_ptr<DTCLib::DTC_Event>                 event;
			std::chrono::time_point<std::chrono::steady_clock> arrival;
		};
		std::map<uint64_t /*baseTag*/, PendingHalf> pendingDTC0_,
		    pendingDTC1_;  // thread-private
		bool     haveMergedTag_     = false;
		uint64_t lastMergedBaseTag_ = 0;
		// read lock-free by the status functions
		std::atomic<uint64_t> mergedEventsCount_{0};
		std::atomic<uint64_t> unmatchedDTC0Count_{0}, unmatchedDTC1Count_{0};
		std::atomic<uint64_t> mergeTimeTotalNs_{0}, mergeTimeMaxNs_{0},
		    mergedBytesTotal_{0};
		std::atomic<size_t>   pendingDTC0Count_{0}, pendingDTC1Count_{0};
		std::atomic<uint64_t> oldestPendingDTC0Tag_{UINT64_MAX},
		    oldestPendingDTC1Tag_{UINT64_MAX};
		bool                  activeMatch_      = false;
		std::atomic<uint64_t> expectedEventTag_ = -1, nextEventWindowTag_ = -1;
		bool                  saveBinaryData_                  = false;
		bool                  saveSubeventHeadersToBinaryData_ = false;
		bool                  doNotResetCounters_              = false;
		bool                  skipBy32_                        = false;
		// "Check ROC Emulator Data": every non-empty block is checked against the emulator
		// pattern seen on the bench (16-bit pairs [constant, counter], counter +2 per pair and
		// continuous per source DTC and link across events) and against the packet count of
		// the first block seen.  Counters are per link; the expected next counter is keyed by
		// (source DTC id << 3 | link) so EVB-mode streams from two DTCs do not mix.
		bool                         checkROCEmulatorData_       = false;
		bool                         evbDrainOnly_               = false;  // EVB mode without event assembly (throughput ceiling of the software sink)
		int                          rocEmulatorExpectedPackets_ = -1;
		std::vector<uint64_t>        rocEmulatorDataErrorsCount_, rocEmulatorPacketCountErrorsCount_;
		std::map<uint16_t, uint16_t> rocEmulatorNextCounter_;
		std::vector<std::string>     rocEmulatorFirstErrors_;

		std::atomic<uint64_t>                      eventsCount_;
		std::atomic<uint64_t>                      subeventsCount_;
		std::atomic<uint64_t>                      mismatchedEventTagsCount_;
		std::vector<std::pair<uint64_t, uint64_t>> mismatchedEventTagJumps_;

		std::atomic<uint64_t> subrunTransitionCount_;
		bool                  lastSubrunBit_ = false;

		std::vector<uint64_t> rocFragmentsCount_, rocFragmentTimeoutsCount_,
		    rocFragmentErrorsCount_, rocPayloadEmptyCount_, rocHeaderTimeoutsCount_,
		    rocPayloadByteCount_;
		std::atomic<uint64_t> evbChunksCount_{0};
		std::atomic<uint64_t> evbTotalDataWordsRead_{0};
		std::atomic<uint64_t> evbCloseFillersCount_{0};
		std::atomic<uint64_t> evbFramingErrors_{0};
		std::atomic<uint32_t> evbStickyErrorsSeen_{0};
		uint32_t              evbStickyIgnoreMask_{0};    // per-build known defects (set by thread)
		uint32_t              evbOperatorIgnoreMask_{0};  // copied from the FE at Start; session-only
		std::atomic<bool>     evbTrafficStarted_{false};
		std::atomic<bool>     evbStatusReadFailed_{false};
		// Per-run count of 0x9370 polls with bit 17 (self-throttle: this DTC is >1024 tags
		// ahead of its slowest peer) set.  hw agent 2026-09-24: this is the register that
		// tells a run that stalled on the throttle from one that completed.
		std::atomic<uint64_t> evbSelfThrottlePolls_{0};
		std::atomic<uint64_t> evbDMABackpressurePolls_{0};  // bit 23: PCIe DMA not ready, software reading too slowly
		std::atomic<uint64_t> evbCreditThrottlePolls_{0};   // bit 18: window has data, destination has no credit
		std::atomic<uint64_t> evbRxBufferHighPolls_{0};     // bit 22: an RX source buffer >= 3/4 full (peer data piling up)
		std::atomic<uint64_t> evbStatusPolls_{0};
		// Per-poll share of every live back-pressure bit 16..23 (index = bit - 16); the four
		// named counters above stay for the existing report rows.  hw agent 2026-10-09 asked
		// for bits 19 (DDR almost full), 20 and 21 as well.
		std::array<std::atomic<uint64_t>, 8> evbLiveBitPolls_{};
		// First time a sticky error bit [15:0] latched during this run: the mask seen on that
		// poll and the delay from traffic start (the "time to first latch" the hw agent asked for).
		std::atomic<bool>     evbFirstStickyValid_{false};
		std::atomic<uint32_t> evbFirstStickyMask_{0};
		std::atomic<int64_t>  evbFirstStickyAfterTrafficUs_{0};
		std::atomic<uint64_t> evbFirstStickyIteration_{0};
		std::atomic<uint64_t> evbFirstStickySubevents_{0};
		// Full 0x9370 at the first poll that saw bit 12 (RX frame size): bits 10/11 on this DTC at that
		// moment tell whether the sender side was clean when the receiver caught a bad beat count
		// (hw agent 2026-10-26).
		std::atomic<bool>                     evbBit12SnapshotValid_{false};
		std::atomic<uint32_t>                 evbBit12Snapshot_{0};
		std::atomic<int64_t>                  evbBit12AfterTrafficUs_{0};
		std::chrono::steady_clock::time_point evbTrafficStartTime_;
		// Software time profile of the EVB loop (steady_clock ns, accumulated per iteration):
		// where the host spends its time between DMA buffers.  DTCLib keeps the per-step split
		// inside GetEVBDataAsEvents (DTC::GetEVBReadProfile).
		std::atomic<uint64_t> evbLoopReaderNs_{0};      // GetEVBDataAsEvents call(s), incl. the 1 ms idle wait
		std::atomic<uint64_t> evbLoopStatusPollNs_{0};  // 0x9370 read + checks + stall snapshots
		std::atomic<uint64_t> evbLoopHandlingNs_{0};    // merge + handleDetachedSubevent per returned event
		std::atomic<uint64_t> evbLoopIterations_{0};
		// 0x9370 sampled on the first idle iteration after the last subevent arrived (~1 loop
		// iteration late, vs ~2 s late for the timeout snapshot); re-armed whenever data resumes
		std::atomic<bool>                                  evbErrAtStallOnsetValid_{false};
		std::atomic<uint32_t>                              evbErrAtStallOnset_{0};
		std::atomic<uint64_t>                              evbErrAtStallOnsetIter_{0};
		std::chrono::time_point<std::chrono::steady_clock> evbErrAtStallOnsetTime_;
		// EVB3 stall/output counters (0x9210-0x9248) sampled when traffic starts and on the first
		// idle iteration after the last subevent (re-armed when data resumes); the difference
		// gives the run's own stall shares, free of the pre-start idle time and the ~17 s wrap
		std::atomic<bool>                     evbStallAtStartValid_{false};
		std::atomic<bool>                     evbStallAtEndValid_{false};
		std::array<std::atomic<uint32_t>, 15> evbStallAtStart_{};  // most recent snapshot (start, then every ~8 s)
		std::array<std::atomic<uint32_t>, 15> evbStallAtEnd_{};
		// 32-bit counters wrap after ~17 s, so the thread re-snapshots every ~8 s and sums the
		// deltas here; the report prints accumulated + (end - last snapshot)
		std::array<std::atomic<uint64_t>, 15>              evbStallAccumulated_{};
		std::chrono::time_point<std::chrono::steady_clock> evbStallLastSnapshotTime_;
		// send window offset row (stats type 0x6 via 0x9160) read every 5 s while data flows:
		// (seconds since the first data, one value per DTC of the cluster); cleared when the
		// next run's data starts, only the most recent evbOffsetRowSnapshotLimit_ are kept
		static constexpr size_t                             evbOffsetRowSnapshotLimit_ = 240;
		std::mutex                                          evbOffsetRowLock_;
		std::deque<std::pair<double, std::vector<int32_t>>> evbOffsetRowSnapshots_;
		std::chrono::time_point<std::chrono::steady_clock>  evbOffsetRowLastSnapshotTime_;

		uint64_t                                           totalSubeventBytesTransferred_;
		std::chrono::time_point<std::chrono::steady_clock> transferStartTime_,
		    transferEndTime_;

		FILE* fp_ = nullptr;

		std::string error_;
		std::string saveBinaryDataFilename_;

		unsigned int          packetThresholdToSave_;
		std::atomic<uint64_t> savedCount_;

		std::map<DTCLib::DTC_Link_ID, bool> rocLinkEnabledLatch_;

	};  // end DetachedBufferTestThreadStruct declaration

	static std::string getDetachedBufferTestStatus(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct);
	static std::string getDetachedBufferTestEVBStatus(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct);
	static uint64_t getDetachedBufferTestReceivedCount(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct);
	static void handleDetachedSubevent(
	    const DTCLib::DTC_SubEvent& subevent,
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	             threadStruct,
	    uint64_t tagOffset =
	        0,                     // subtracted from the subevent tag before the expected-tag check
	    uint8_t sourceGroup = 0);  // 0 = DTC_0 half / non-merge, 1 = DTC_1 half

	static std::shared_ptr<DTCLib::DTC_Event> buildMergedDetachedEvent(
	    const DTCLib::DTC_Event& half0, const DTCLib::DTC_Event& half1, uint64_t baseTag);
	static void stageDetachedHalf(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	                                       threadStruct,
	    std::shared_ptr<DTCLib::DTC_Event> half,
	    bool                               fromDTC1,
	    std::vector<MergedDetachedEvent>&  mergedOut);
	static void mergeDetachedEvents(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	                                                     threadStruct,
	    std::vector<std::shared_ptr<DTCLib::DTC_Event>>& eventsFromDTC0,
	    std::vector<std::shared_ptr<DTCLib::DTC_Event>>& eventsFromDTC1,
	    std::vector<MergedDetachedEvent>&                mergedOut);
	static std::string getDetachedMergeStatus(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct,
	    int labelWidth);
	static void resetDetachedMergeState(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct);
	static void handleMergedDetachedEvents(
	    std::vector<MergedDetachedEvent>& merged,
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct);

	void initDetachedBufferTest(uint64_t           initialEventWindowTag,
	                            bool               saveBinaryDataToFile,
	                            const std::string& filename,
	                            bool               saveSubeventHeadersToDataFile,
	                            bool               doNotResetCounters,
	                            bool               skipBy32,
	                            uint32_t           packetThresholdToSave,
	                            bool               inEVBMode = false);

	std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	    bufferTestThreadStruct_;

  private:
	void        createROCs(void);
	void        registerFEMacros(void);
	std::string getEVBWireParity(void);

	// Operator-set 0x9370 bits to ignore in the EVB start gate and run-validity check for
	// this session only (FE Macro "EVB Start-Gate Ignore Mask").  OR-ed with the per-build
	// known-defect list; cleared on otsdaq restart.  The bits stay visible in every report.
	uint32_t              evbOperatorIgnoreMask_ = 0;
	bool                  checkROCEmulatorData_  = false;  // Buffer Test Detached input, copied into the thread struct at Start
	bool                  evbDrainOnly_          = false;  // Buffer Test Detached input, copied into the thread struct at Start
	DTCFrontEndInterface* findPeerDTCFrontEnd(int deviceIndex, std::string& visibleList);
	void                  requireNoMergeReaderOnThisDTC(void);

	int          timing_chain_first_substep_ = -1;
	unsigned int configSubsystemIterationTurn_ =
	    (unsigned int)-1;  // which subsystem-iteration this DTC configures in; -1 = not yet decided
	bool rtfPhaseEdgeRetried_ = false;
	std::string
	             rtfPhaseEdgeRetryDetail_;  // populated when edge-flip retry runs, included in error if verify still fails
	int          dtc_location_in_chain_ = -1;
	unsigned int runningCallCount_      = 0;
	// start(): set when the last start step is done; running() then resumes the
	// Slow Controls workloop that start() paused
	std::atomic<bool>       resumeSlowControlsWhenRunning_{false};  // start() and running() are different threads
	unsigned int            roc_mask_          = 0;
	unsigned int            roc_emulated_mask_ = 0;
	bool                    has_real_roc_flow_ = false;
	std::string             real_roc_flow_reason_;
	bool                    emulate_cfo_         = true;
	bool                    enable_software_drp_ = false;  ///< from DTCInterfaceTable EnableSoftwareDataRequestMode; when true, Autogenerate DRP is never enabled
	DTCLib::DTCSoftwareCFO* EmulatedCFO_;
	uint64_t                next_starting_cfoem_event_window_tag_ = 0;

	std::ofstream datafile_[8];

	struct EVBBRAMSnapshot
	{
		std::chrono::steady_clock::time_point         timestamp;
		std::map<uint16_t /*type<<8|slot*/, uint32_t> values;
	};
	EVBBRAMSnapshot evbBRAMSnapshot_;

	std::map<std::string /*ROC UID*/, std::unique_ptr<ROCCoreVInterface>> rocs_;
	std::map<DTCLib::DTC_Link_ID, bool>                                   rocRunningStatus_;
	std::map<std::string /*ROC UID*/, std::string /*firmware version*/>   rocFirmwareVersions_;  // read as each ROC is configured; cleared at every Configure
	void                                                                  recordROCFirmwareVersion(const std::string& rocUID, ROCCoreVInterface& roc);

	std::map<std::string /*DTC's FEMacro name*/,
	         std::pair<std::string /*ROC UID*/, std::string /*ROC's FEMacro name*/>>
	    rocFEMacroMap_;

	static void detachedBufferTestThread(
	    std::shared_ptr<DTCFrontEndInterface::DetachedBufferTestThreadStruct>
	        threadStruct);

  public:
	void        SetupROCs(__ARGS__);
	std::string SetupROCs(DTCLib::DTC_Link_ID            rocLinkIndex,
	                      bool                           rocRxTxEnable,
	                      bool                           rocTimingEnable,
	                      bool                           rocEmulationEnable,
	                      DTCLib::DTC_ROC_Emulation_Type rocEmulationType,
	                      uint32_t                       size,
	                      bool                           blockNullHeartbeats     = false,
	                      bool                           resequenceNonNullEvents = false,
	                      bool                           autoGenDRPPerROC        = false,
	                      std::optional<bool>            dcsOnlyLink             = std::nullopt /* unset := leave unchanged */);
	void        setDCSOnlyLinks(DTCLib::DTC_Link_ID rocLinkIndex /* -1 := all ROC links */,
	                            bool                dcsOnly);
	void        ReadROC(__ARGS__);
	void        ROCFirmwareInventory(__ARGS__);
	void        ListFirmwareDirectory(__ARGS__);
	void        WriteROC(__ARGS__);
	void        BlockReadROC(__ARGS__);
	void        BlockWriteROC(__ARGS__);
	void        WriteExternalROCRegister(__ARGS__);
	void        ReadExternalROCRegister(__ARGS__);
	void        DTCHighRateBlockCheck(__ARGS__);

	void DTCHighRateDCSCheck(__ARGS__);
	void RunROCFEMacro(__ARGS__);
	void DTCSendHeartbeatAndDataRequest(__ARGS__);
	void ResetLossOfLockCounter(__ARGS__);
	void GetDTCErrors(__ARGS__);
	void SpyBuffer(__ARGS__);
	void ReleaseAllDAQBuffers(__ARGS__);
	void GetLinkLockStatus(__ARGS__);
	void SelectJitterAttenuatorSource(__ARGS__);
	void WriteDTC(__ARGS__);
	void ReadDTC(__ARGS__);
	void SetCFOEventModeRequiredMask(__ARGS__);
	void ReadCFOEventModeRequiredMask(__ARGS__);

	void configureHardwareDevMode(__ARGS__);
	void ConfigureForTimingChain(__ARGS__);

	std::string getCFORTFSettingsStatusAndErrors();

	void DTCCounters(__ARGS__);
	void readRxDiagFIFO(__ARGS__);
	void readTxDiagFIFO(__ARGS__);
	void GetRTFInterfaceStatus(__ARGS__);
	void RTFMarkerOffsetApply(__ARGS__);
	void FixCFOClockEdge(__ARGS__);
	void EVBHighLevelCounters(__ARGS__);
	void ROCResetLink(__ARGS__);
	void HeaderFormatTest(__ARGS__);

	void DTCInstantiate(__ARGS__);
	void ResetDTCLinks(__ARGS__);
	void EnableDTCLink(__ARGS__);

	void SoftReset(__ARGS__) override;

	void ResetPCIe(__ARGS__);
	void ResetCFOLinkRx(__ARGS__);
	void ResetCFOLinkTx(__ARGS__);
	void ResetCFOLinkRxPLL(__ARGS__);
	void ResetCFOLinkTxPLL(__ARGS__);

	void GetDTCIdAndEVBInfo(__ARGS__);
	void SetDTCIdAndEVBInfo(__ARGS__);
	void EVBInit(__ARGS__);
	void EVBStatus(__ARGS__);
	void EVBTimingChainReadout(__ARGS__);
	void ExerciseLink7Reset(__ARGS__);
	void SetEVBStartGateIgnoreMask(__ARGS__);
	void SetupEVBIdlePackets(__ARGS__);
	void EVBMarkerDelayReadOrSet(__ARGS__);
	void EVBPlanningGapReadOrSet(__ARGS__);

	// void 								ResetEVBLinkRx						(__ARGS__);
	// void 								ResetEVBLinkTx						(__ARGS__);
	// void 								ResetEVBLinkRxTxPLL					(__ARGS__);

	void        SetupCFOInterface(__ARGS__);
	std::string SetupCFOInterface(int  forceCFOedge,
	                              bool useCFOemulator,
	                              bool alsoSetupJA,
	                              bool cfoRxTxEnable,
	                              bool enableAutogenDRP,
	                              int  permanentOffset     = 0,
	                              int  idelayTapValue      = -1,
	                              int  rtfPunchedClockEdge = 0);
	void        SetCFOEmulatorOnOffSpillEmulation(__ARGS__);
	std::string SetCFOEmulatorOnOffSpillEmulation(bool               enable,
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
	                                              bool               inEVBMode = false);
	void        SetCFOEmulatorFixedWidthEmulation(__ARGS__);
	std::string SetCFOEmulatorFixedWidthEmulation(bool               enable,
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
	                                              bool               inEVBMode = false);

	void BufferTest(__ARGS__);
	void PatternTest(__ARGS__);
	void BufferTest_detached(__ARGS__);

	void SoftwareDataRequest(__ARGS__);
	void PunchedClock(__ARGS__);

	void CFOEmulatorLoopbackTest(__ARGS__);
	void CFOEmulatorLoopbackTests(__ARGS__);
	void ManualLoopbackSetup(__ARGS__);

	void ProgramROCs(__ARGS__);
	void ProgramROCsSafe(__ARGS__);  // segmented, verified, retried upload; IAP only of a verified image

	void ValidateDTCControlRegisters(__ARGS__);
};
}  // namespace ots
#endif
