#ifndef _ots_ROCCoreVInterface_h_
#define _ots_ROCCoreVInterface_h_

#include <sstream>
#include <string>
#include "dtcInterfaceLib/DTC.h" /* for DTC data types*/
#include "otsdaq/FECore/FEVInterface.h"

namespace ots
{
class ROCCoreVInterface : public FEVInterface
{
  public:
	ROCCoreVInterface(const std::string&       rocUID,
	                  const ConfigurationTree& theXDAQContextConfigTree,
	                  const std::string&       interfaceConfigurationPath);

	~ROCCoreVInterface(void);

	// state machine
	//----------------
	void configure(void) override;
	void halt(void) override;
	void pause(void) override;
	void resume(void) override;
	void start(std::string runNumber) override;
	void stop(void) override;
	bool running(void) override;

	//----------------
	void universalRead(char* address, char* readValue) override;
	void universalWrite(char* address, char* writeValue) override;
	//----------------

	// write and read to registers
	//	Philosophy: call writeRegister/readRegister/readBlock/writeBlock and it will choose the ROC or software emulator implementation
	//      For each, there is a "ROC" and "Emulator" version:   readROCRegister/readEmulatorRegister/readROCBlock/readEmulatorBlock/writeROCRegister/writeEmulatorRegister
	void               writeRegister(DTCLib::roc_address_t address,
	                                 DTCLib::roc_data_t    writeData);  // chooses ROC or Emulator version
	DTCLib::roc_data_t readRegister(
	    DTCLib::roc_address_t address);  // chooses ROC or Emulator version
	void readBlock(std::vector<DTCLib::roc_data_t>& data,
	               DTCLib::roc_address_t            address,
	               uint16_t                         wordCount,
	               bool                             incrementAddress);  // chooses ROC or Emulator version
	void writeBlock(const std::vector<DTCLib::roc_data_t>& writeData,
	                DTCLib::roc_address_t                  address,
	                bool                                   incrementAddress,
	                bool                                   requestAck = true);  // chooses ROC or Emulator version

	virtual void writeROCRegister(
	    DTCLib::roc_address_t address,
	    DTCLib::roc_data_t
	        writeData);  //all definitions are likely the same for all ROCs.. = 0;  // pure virtual, must define in inheriting children
	virtual DTCLib::roc_data_t readROCRegister(
	    DTCLib::roc_address_t
	        address);  //all definitions are likely the same for all ROCs.. pure virtual, must define in inheriting children
	virtual void readROCBlock(
	    std::vector<DTCLib::roc_data_t>& data,
	    DTCLib::roc_address_t            address,
	    uint16_t                         wordCount,
	    bool
	        incrementAddress);  //all definitions are likely the same for all ROCs.. {throw std::runtime_error("UNDEFINED BLOCK ROC READ");}; // pure virtual, must define in inheriting children
	virtual void writeROCBlock(
	    const std::vector<DTCLib::roc_data_t>& writeData,
	    DTCLib::roc_address_t                  address,
	    bool                                   incrementAddress,
	    bool                                   requestAck =
	        true);  //all definitions are likely the same for all ROCs.. {throw std::runtime_error("UNDEFINED BLOCK ROC WRITE");};     // pure virtual, must define in inheriting children

	virtual void writeEmulatorRegister(
	    DTCLib::roc_address_t address,
	    DTCLib::roc_data_t
	        writeData) = 0;  // pure virtual, must define in inheriting children
	virtual DTCLib::roc_data_t readEmulatorRegister(
	    DTCLib::roc_address_t
	        address) = 0;  // pure virtual, must define in inheriting children
	virtual void readEmulatorBlock(std::vector<DTCLib::roc_data_t>& data,
	                               DTCLib::roc_address_t            address,
	                               uint16_t                         wordCount,
	                               bool                             incrementAddress)
	{
		throw std::runtime_error("UNDEFINED BLOCK EMULATOR READ");
	};  // pure virtual, must define in inheriting children
	virtual void writeEmulatorBlock(const std::vector<DTCLib::roc_data_t>& writeData,
	                                DTCLib::roc_address_t                  address,
	                                bool                                   incrementAddress,
	                                bool                                   requestAck = true)
	{
		throw std::runtime_error("UNDEFINED BLOCK EMULATOR WRITE");
	};  // pure virtual, must define in inheriting children

	// virtual specific ROC functions
	virtual void GetStatus(__ARGS__)
	{
		__SS__ << "TODO";
		__SET_ARG_OUT__("Result", ss.str());
	};  // virtual, must define in inheriting children
	void GetFirmwareVersion(__ARGS__)
	{
		__SET_ARG_OUT__("Result", getFirmwareVersion());
	};
	virtual std::string getFirmwareVersion(void)
	{
		// thrown without the Error printout of __SS_THROW__: the DTC reads the version of every ROC
		//	at Configure and records this text for a ROC type without a version read
		throw std::runtime_error(
		    "firmware version read is not implemented for this ROC type");
		return "";
	}  // virtual, define in inheriting children
	void                checkExpectedFirmwareVersion(void);  // called by the parent DTC once thisDTC_ is ready and the ROC link is up
	virtual std::string getFirmwareInventoryHeader(void)
	{
		return "";
	}
	virtual std::string getFirmwareInventoryRow(void)
	{
		__SS__ << "TODO";
		__SS_THROW__;
		return "";
	}  // virtual, must define in inheriting children
	virtual std::string getFirmwareInventoryJSON(void)
	{
		return "{}";
	}  // virtual, returns JSON object with firmware inventory fields

	virtual int readInjectedPulseTimestamp(void)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void writeDelay(uint16_t delay)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // 5ns steps // virtual, must
	// define in inheriting children
	virtual int readDelay(void)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // 5ns steps // virtual, must define in inheriting children

	virtual int readDTCLinkLossCounter(void)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void resetDTCLinkLossCounter(void)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children

	virtual bool isActionDone(DTCLib::roc_data_t* readStatus        = nullptr,
	                          bool                releaseLockOnDone = false)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children /// consider using actionLock_ to protect/lock this link/ROC from starting more than one action
	virtual void readSPIFlashBlock(std::vector<uint16_t>& readData,
	                               uint32_t               startAddress,
	                               uint16_t               numberOfBytes)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void launchSPIFlashBlockRead(uint32_t startAddress, uint16_t numberOfBytes)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void collectSPIFlashBlockRead(std::vector<uint16_t>& readData,
	                                      uint16_t               numberOfBytes)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void writeSPIFlashDirectory(const std::vector<uint32_t>& imageAddresses,
	                                    bool                         waitForDone = true)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void writeSPIFlashBlock(const std::vector<uint16_t>& writeData,
	                                uint32_t                     startAddress,
	                                bool                         waitForDone = true)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void eraseSPIFlashBlock(uint32_t eraseSize,
	                                uint32_t startAddress,
	                                bool     waitForDone = true)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void programFromSPIByIndex(uint8_t index, bool waitForDone = true)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void programFromSPIByAddress(uint32_t startAddress, bool waitForDone = true)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void autoProgramFromSPI(bool waitForDone = true)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children
	virtual void forceClearActionLock(void)
	{
		__SS__ << "TODO";
		__SS_THROW__;
	};  // virtual, must define in inheriting children

	// ROC debugging functions
	void        registerFEMacros(void);
	void        highRateCheck(unsigned int loops,
	                          unsigned int baseAddress,
	                          unsigned int correctRegisterValue0,
	                          unsigned int correctRegisterValue1);
	static void highRateCheckThread(ROCCoreVInterface* roc,
	                                unsigned int       loops,
	                                unsigned int       baseAddress,
	                                unsigned int       correctRegisterValue0,
	                                unsigned int       correctRegisterValue1);

	void        highRateBlockCheck(unsigned int loops,
	                               unsigned int baseAddress,
	                               unsigned int correctRegisterValue0,
	                               unsigned int correctRegisterValue1);
	static void highRateBlockCheckThread(ROCCoreVInterface* roc,
	                                     unsigned int       loops,
	                                     unsigned int       baseAddress,
	                                     unsigned int       correctRegisterValue0,
	                                     unsigned int       correctRegisterValue1);

	inline DTCLib::DTC_Link_ID getLinkID(void) { return linkID_; }

	// hardware access
	//----------------
	virtual mu2edev* getDevice(void)
	{
		if(!thisDTC_)
		{
			__SS__ << "thisDTC_ pointer has not been initialized! "
			       << StringMacros::stackTrace();
			__SS_THROW__;
		}
		return thisDTC_->GetDevice();
	};
	virtual inline DTCLib::DTC* getDTC(void)
	{
		if(!thisDTC_)
		{
			__SS__ << "thisDTC_ pointer has not been initialized! "
			       << StringMacros::stackTrace();
			__SS_THROW__;
		}
		return thisDTC_;
	};
	virtual void onDTCReady() {};  // can be overridden by inheriting class to know when thisDTC_ is ready to use (which is after the ROC constructor completes)

	// bool         									emulatorMode_; // Deprecated! Use mu2esim in mu2e-pcie-utils
	bool         emulatedInDTC_ = false;
	DTCLib::DTC* thisDTC_;

  protected:
	DTCLib::DTC_Link_ID linkID_;
	const unsigned int  delay_;
	std::string         expectedFirmwareVersion_;  // from ExpectedFirmwareVersion field, empty = not enforced

	//----------------- Emulator members
	// return false when done with workLoop
  public:
	virtual bool emulatorWorkLoop(void)
	{
		__COUT__
		    << "This is an empty emulator work loop! this function should be overridden "
		       "by the derived class."
		    << __E__;
		//__SS_THROW__;

		return false;
	}  // end emulatorWorkLoop()

	static void emulatorThread(ROCCoreVInterface* roc)
	{
		roc->emulatorWorkLoopRunning_ = true;

		bool stillWorking = true;
		while(!roc->emulatorWorkLoopExit_ && stillWorking)
		{
			//__COUT__ << "Calling emulator Work Loop..." << __E__;

			{
				// lockout member variables for the remainder of the scope
				// this guarantees the emulator thread can safely access the members
				//	Note: other functions (e.g. write and read) must also lock for
				// this to work!
				std::lock_guard<std::mutex> lock(roc->workLoopMutex_);
				stillWorking = roc->emulatorWorkLoop();
			}

			usleep(roc->emulatorWorkLoopPeriod_ /*microseconds*/);
		}
		__COUT__ << "Exited emulator Work Loop." << __E__;

		roc->emulatorWorkLoopRunning_ = false;
	}  // end emulatorThread()

  protected:
	const unsigned int emulatorWorkLoopPeriod_;  // in microseconds
	volatile bool      emulatorWorkLoopExit_;

  private:
	volatile bool emulatorWorkLoopRunning_;

	std::mutex workLoopMutex_;

	//----------------- end Emulator members

};  // end ROCCoreVInterface declaration

}  // namespace ots

#endif
