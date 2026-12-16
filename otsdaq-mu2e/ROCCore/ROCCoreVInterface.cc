#include "otsdaq-mu2e/ROCCore/ROCCoreVInterface.h"
#include "otsdaq/Macros/InterfacePluginMacros.h"

using namespace ots;

//=========================================================================================
ROCCoreVInterface::ROCCoreVInterface(const std::string&       rocUID,
                                     const ConfigurationTree& theXDAQContextConfigTree,
                                     const std::string&       theConfigurationPath)
    : FEVInterface(rocUID, theXDAQContextConfigTree, theConfigurationPath)
    , thisDTC_(0)
    , delay_(getSelfNode().getNode("EventWindowDelayOffset").getValue<unsigned int>())
    , emulatorWorkLoopPeriod_(1 * 1000 * 1000 /*1 sec in microseconds*/)
    , emulatorWorkLoopExit_(false)
    , emulatorWorkLoopRunning_(false)
{
	__FE_COUT__ << "Constructing..." << __E__;

	INIT_MF("." /*directory used is USER_DATA/LOG/.*/);

	//Since ROCs are a subinterface (with a different configuration tree path), the interfaceType_ needs to be defined
	interfaceType_ = theXDAQContextConfigTree_.getBackNode(theConfigurationPath_)
	                     .getNode(FEVInterface::interfaceUID_)
	                     .getNode("ROCInterfacePluginName")
	                     .getValue<std::string>();
	__FE_COUTTV__(interfaceType_);

	FEVInterface::universalAddressSize_ = sizeof(uint16_t);
	FEVInterface::universalDataSize_    = sizeof(uint16_t);
	linkID_ =
	    DTCLib::DTC_Link_ID(getSelfNode().getNode("linkID").getValue<unsigned int>());

	__FE_COUT__ << "ROCCoreVInterface instantiated with link: " << linkID_
	            << " and EventWindowDelayOffset = " << delay_ << __E__;

	//ROC firmware design version to enforce, if exists in config
	//	(checked by the parent DTC in checkExpectedFirmwareVersion(), since the readback
	//	needs thisDTC_ and the inheriting class getFirmwareVersion(), neither ready in this constructor)
	try
	{
		expectedFirmwareVersion_ =
		    getSelfNode().getNode("ExpectedFirmwareVersion").getValue();
	}
	catch(const std::runtime_error& e)
	{
		//ignoring missing field, so not enforcing firmware version
	}

	registerFEMacroFunction(
	    "Get ROC Status",
	    static_cast<FEVInterface::frontEndMacroFunction_t>(&ROCCoreVInterface::GetStatus),
	    std::vector<std::string>{},          //inputs parameters
	    std::vector<std::string>{"Result"},  //output parameters
	    1);                                  // requiredUserPermissions
	registerFEMacroFunction("Get ROC Firmware Version",
	                        static_cast<FEVInterface::frontEndMacroFunction_t>(
	                            &ROCCoreVInterface::GetFirmwareVersion),
	                        std::vector<std::string>{},          //inputs parameters
	                        std::vector<std::string>{"Result"},  //output parameters
	                        1);  // requiredUserPermissions

	__FE_COUT__ << "Constructed." << __E__;
}  // end constructor()

//==========================================================================================
ROCCoreVInterface::~ROCCoreVInterface(void)
{
	// NOTE:: be careful not to call __FE_COUT__ decoration because it uses the
	// tree and it may already be destructed partially
	// Instead use __GEN_COUT__ which decorates using mfSubject_
	__GEN_COUT__ << "Destructing..." << __E__;

	while(emulatorWorkLoopRunning_)
	{
		__GEN_COUT__ << "Attempting to exit thread..." << __E__;
		emulatorWorkLoopExit_ = true;
		sleep(1);
	}

	__GEN_COUT__ << "Work Loop thread is not running." << __E__;

	__GEN_COUT__ << "Destructed." << __E__;
}  // end destructor()

//==================================================================================================
// checkExpectedFirmwareVersion
//	Called by the parent DTC during configure, after thisDTC_ is set and the ROC link is
//	ready, so getFirmwareVersion() is the inheriting class implementation reading the ROC.
void ROCCoreVInterface::checkExpectedFirmwareVersion(void)
{
	if(expectedFirmwareVersion_ == "")
		return;  //not enforced

	std::string designVersionReadback = getFirmwareVersion();
	__FE_COUTV__(designVersionReadback);

	if(expectedFirmwareVersion_ != designVersionReadback)
	{
		__FE_SS__ << "ROC firmware design version '" << designVersionReadback
		          << "' does not match required version '" << expectedFirmwareVersion_
		          << "'" << __E__;
		__FE_SS_THROW__;
	}
	__FE_COUT__ << "ROC firmware design version matches required version '"
	            << expectedFirmwareVersion_ << "'" << __E__;
}  // end checkExpectedFirmwareVersion()

//==================================================================================================
void ROCCoreVInterface::writeRegister(DTCLib::roc_address_t address,
                                      DTCLib::roc_data_t    writeData)
{
	__FE_COUT__ << "Calling write ROC register: link number " << std::dec << linkID_
	            << ", address = " << address << ", write data = " << writeData << __E__;

	return writeROCRegister(address, writeData);
}  // end writeRegister()

//==================================================================================================
DTCLib::roc_data_t ROCCoreVInterface::readRegister(DTCLib::roc_address_t address)
try
{
	__FE_COUT__ << "Calling read ROC register: link number = " << std::dec << linkID_
	            << ", address = " << address << __E__;

	return readROCRegister(address);
}  // end readRegister()
catch(...)
{
	// A failed read is reported once, by the caller that handles it: the stack trace
	//	goes into the exception message instead of a printout here.
	__FE_SS__ << "ROC register read failed (link " << std::dec << linkID_
	          << ", address 0x" << std::hex << address << std::dec << "). ";
	try
	{
		throw;
	}
	catch(const std::exception& e)
	{
		ss << "Exception message: " << e.what() << "\n\n"
		   << StringMacros::stackTrace() << __E__;
		__SS_ONLY_THROW__;
	}
	catch(...)
	{
		__FE_COUT_ERR__ << ss.str() << "Unknown exception.\n\n"
		                << StringMacros::stackTrace() << __E__;
		throw;
	}
}  // end readRegister() catch

//==================================================================================================
void ROCCoreVInterface::readBlock(std::vector<DTCLib::roc_data_t>& data,
                                  DTCLib::roc_address_t            address,
                                  uint16_t                         wordCount,
                                  bool                             incrementAddress)
{
	__FE_COUT__ << "Calling read ROC block: link number " << std::dec << linkID_
	            << ", address = " << address << ", wordCount = " << wordCount
	            << ", incrementAddress = " << incrementAddress << __E__;

	return readROCBlock(data, address, wordCount, incrementAddress);
}  // end readBlock()

//==================================================================================================
void ROCCoreVInterface::writeBlock(const std::vector<DTCLib::roc_data_t>& writeData,
                                   DTCLib::roc_address_t                  address,
                                   bool incrementAddress,
                                   bool requestAck /* = true */)
{
	__FE_COUT__ << "Calling write ROC block: link number " << std::dec << linkID_
	            << ", address = " << address << ", wordCount = " << writeData.size()
	            << ", incrementAddress = " << incrementAddress
	            << ", requestAck = " << requestAck << __E__;

	return writeROCBlock(writeData, address, incrementAddress, requestAck);
}  // end readBlock()

//==========================================================================================
// universalRead
//	Must implement this function for Macro Maker and Slow Controls to work with this
// interface. 	When Macro Maker calls:
//		- address will be a [universalAddressSize_] byte long char array
//		- returnValue will be a [universalDataSize_] byte long char
// array
//		- expects exception thrown on failure/timeout
void ROCCoreVInterface::universalRead(char* address, char* returnValue)
{
	__FE_COUTS__(20) << "ROC READ" << __E__;

	(*((DTCLib::roc_data_t*)returnValue)) =
	    readRegister(*((DTCLib::roc_address_t*)address));
}  // end universalRead()

//=====================================================================================
// universalWrite
//	Must implement this function for Macro Maker to work with this
// interface. 	When Macro Maker calls:
//		- address will be a [universalAddressSize_] byte long char array
//		- writeValue will be a [universalDataSize_] byte long char array
void ROCCoreVInterface::universalWrite(char* address, char* writeValue)
{
	__FE_COUTS__(20) << "ROC WRITE" << __E__;

	writeRegister(*((DTCLib::roc_address_t*)address), *((DTCLib::roc_data_t*)writeValue));
}  // end universalWrite()

//==================================================================================================
void ROCCoreVInterface::writeROCRegister(uint16_t address, uint16_t data_to_write)
{
	__FE_COUT__ << "Calling write ROC register: link number " << std::dec << linkID_
	            << ", address = " << address << ", write data = " << data_to_write
	            << __E__;

	bool acknowledge_request = false;

	thisDTC_->WriteROCRegister(linkID_, address, data_to_write, acknowledge_request, 0);
}  // end writeROCRegister()

//==================================================================================================
uint16_t ROCCoreVInterface::readROCRegister(uint16_t address)
{
	__FE_COUT__ << "Calling read ROC register: link number " << std::dec << linkID_
	            << ", address = " << address << __E__;

	uint16_t read_data = 0;

	try
	{
		read_data = thisDTC_->ReadROCRegister(linkID_, address, 200);
	}
	catch(...)
	{
		// not reported here: the exception has the details and is reported by the caller
		// read_data = -999;
		throw;
	}

	return read_data;
}  // end readROCRegister()

//==================================================================================================
void ROCCoreVInterface::readROCBlock(std::vector<DTCLib::roc_data_t>& data,
                                     DTCLib::roc_address_t            address,
                                     uint16_t                         numberOfReads,
                                     bool                             incrementAddress)
{
	__FE_COUT__ << "Calling read ROC block: link number " << std::dec << linkID_
	            << ", address = " << address << ", numberOfReads = " << numberOfReads
	            << ", incrementAddress = " << incrementAddress << __E__;

	__FE_COUTV__(data.size());
	thisDTC_->ReadROCBlock(data, linkID_, address, numberOfReads, incrementAddress, 0);
	__FE_COUTV__(data.size());

	if(data.size() != numberOfReads)
	{
		__FE_SS__ << "ROC block read failed, expecting " << numberOfReads
		          << " words, and read " << data.size() << " words." << __E__;
		__FE_SS_THROW__;
	}

}  // end readROCBlock()

//==================================================================================================
void ROCCoreVInterface::writeROCBlock(const std::vector<DTCLib::roc_data_t>& writeData,
                                      DTCLib::roc_address_t                  address,
                                      bool incrementAddress,
                                      bool requestAck /* = true */)
{
	__FE_COUT__ << "Calling write ROC block: link number " << std::dec << linkID_
	            << ", address = " << address << ", numberOfWrites = " << writeData.size()
	            << ", incrementAddress = " << incrementAddress << __E__;

	thisDTC_->WriteROCBlock(
	    linkID_, address, writeData, false /* requestAck */, incrementAddress, 0);

}  // end writeROCBlock()

////==================================================================================================
// int ROCCoreVInterface::readInjectedPulseTimestamp() { return this->readRegister(12); }
//
////==================================================================================================
// void ROCCoreVInterface::writeDelay(unsigned delay)
//{
//	this->writeRegister(21, delay);
//	return;
//}
//
////==================================================================================================
// int ROCCoreVInterface::readDelay() { return this->readRegister(7); }
//
////==================================================================================================
// int ROCCoreVInterface::readDTCLinkLossCounter() { return this->readRegister(8); }
//
////==================================================================================================
// void ROCCoreVInterface::resetDTCLinkLossCounter()
//{
//	this->writeRegister(24, 0x1);
//	return;
//}

//==================================================================================================
void ROCCoreVInterface::highRateCheck(unsigned int loops,
                                      unsigned int baseAddress,
                                      unsigned int correctRegisterValue0,
                                      unsigned int correctRegisterValue1)
{
	__FE_COUT__ << "Starting the high rate check... " << __E__;

	std::thread(
	    [](ROCCoreVInterface* roc,
	       unsigned int       loops,
	       unsigned int       baseAddress,
	       int                correctRegisterValue0,
	       int                correctRegisterValue1) {
		    ROCCoreVInterface::highRateCheckThread(
		        roc, loops, baseAddress, correctRegisterValue0, correctRegisterValue1);
	    },
	    this,
	    loops,
	    baseAddress,
	    correctRegisterValue0,
	    correctRegisterValue1)
	    .detach();

	__FE_COUT__ << "Thread launched..." << __E__;
}

//==================================================================================================
void ROCCoreVInterface::highRateCheckThread(ROCCoreVInterface* roc,
                                            unsigned int       loops,
                                            unsigned int       baseAddress,
                                            unsigned int       correctRegisterValue0,
                                            unsigned int       correctRegisterValue1)
try
{
	__COUT__ << roc->interfaceUID_ << "Starting the high rate check... " << __E__;
	srand(time(NULL));

	int          r;
	unsigned int val;
	// int          loops  = loops;//10 * 1000;
	int cnt    = 0;
	int cnts[] = {0, 0};

	unsigned int correct[] = {correctRegisterValue0,
	                          correctRegisterValue1};  //{4860, 10};

	for(unsigned int i = 0; i < loops; i++)
		for(unsigned int j = 0; j < 2; j++)
		{
			r = rand() % 100;
			__COUT__ << roc->interfaceUID_ << i << "\t of " << loops << "\tx " << r
			         << " :\t read register " << baseAddress + j << __E__;

			for(int rr = 0; rr < r; rr++)
			{
				++cnt;
				++cnts[j];
				val = roc->readRegister(baseAddress + j);
				if(val != correct[j])
				{
					__SS__ << roc->interfaceUID_ << i << "\tx " << r << " :\t "
					       << "read register " << baseAddress + j << ". Mismatch on read "
					       << val << " vs " << correct[j]
					       << ". Read failed on read number " << cnt << __E__;
					__COUT__ << ss.str();
					__SS_THROW__;
				}
			}
		}

	__COUT__ << roc->interfaceUID_
	         << "Completed high rate check. Number of reads: " << cnt
	         << ", firstRegCnt=" << cnts[0] << ", secondRegcnt=" << cnts[1] << __E__;
}  // end highRateCheckThread()
catch(...)
{
	__SS__ << roc->interfaceUID_ << "Error caught. Check printouts!" << __E__;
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
	__COUTV__(ss.str());
}  // end highRateCheckThread() catch

//==================================================================================================
void ROCCoreVInterface::highRateBlockCheck(unsigned int loops,
                                           unsigned int baseAddress,
                                           unsigned int correctRegisterValue0,
                                           unsigned int correctRegisterValue1)
{
	__FE_COUT__ << "Starting the high rate block check... " << __E__;

	std::thread(
	    [](ROCCoreVInterface* roc,
	       unsigned int       loops,
	       unsigned int       baseAddress,
	       int                correctRegisterValue0,
	       int                correctRegisterValue1) {
		    ROCCoreVInterface::highRateBlockCheckThread(
		        roc, loops, baseAddress, correctRegisterValue0, correctRegisterValue1);
	    },
	    this,
	    loops,
	    baseAddress,
	    correctRegisterValue0,
	    correctRegisterValue1)
	    .detach();

	__FE_COUT__ << "Thread launched..." << __E__;
}

//==================================================================================================
void ROCCoreVInterface::highRateBlockCheckThread(ROCCoreVInterface* roc,
                                                 unsigned int       loops,
                                                 unsigned int       baseAddress,
                                                 unsigned int       correctRegisterValue0,
                                                 unsigned int       correctRegisterValue1)
try
{
	__COUT__ << roc->interfaceUID_ << "Starting the high rate block check... " << __E__;
	srand(time(NULL));

	int                   r;
	std::vector<uint16_t> val;
	// int          loops  = loops;//10 * 1000;
	int cnt    = 0;
	int cnts[] = {0, 0};

	unsigned int correct[] = {correctRegisterValue0,
	                          correctRegisterValue1};  //{4860, 10};

	for(unsigned int i = 0; i < loops; i++)
		for(unsigned int j = 0; j < 2; j++)
		{
			r = rand() % 100;
			__COUT__ << roc->interfaceUID_ << i << "\t of " << loops << "\tx " << r
			         << " :\t read register " << baseAddress + j << __E__;

			roc->readBlock(val, baseAddress + j, r, 0);

			if(val.size() != 0)
			{
				for(size_t rr = 0; rr < val.size(); rr++)
				{
					++cnt;
					++cnts[j];

					if(val[rr] != correct[j])
					{
						__SS__ << roc->interfaceUID_ << i << "\tx " << r << " :\t "
						       << "read register " << baseAddress + j
						       << ". Mismatch on read " << val[rr] << " vs " << correct[j]
						       << ". Read failed on read number " << cnt << __E__;
						__COUT__ << ss.str();
						__SS_THROW__;
					}
				}
			}
			else
			{
				__COUT__ << roc->interfaceUID_ << i << " buffer size 0! " << __E__;
			}
		}

	__COUT__ << roc->interfaceUID_
	         << "Completed high rate block check. Number of reads: " << cnt
	         << ", firstRegCnt=" << cnts[0] << ", secondRegcnt=" << cnts[1] << __E__;
}  // end highRateBlockCheckThread()
catch(...)
{
	__SS__ << roc->interfaceUID_ << "Error caught. Check printouts!" << __E__;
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
	__COUTV__(ss.str());
}  // end highRateBlockCheckThread() catch

//==================================================================================================
void ROCCoreVInterface::configure(void)
try
{
	//	// __COUT_INFO__ << "......... Clear DCS FIFOs" << __E__;
	//	// this->writeRegister(0,1);
	//	// this->writeRegister(0,0);
	//
	//	// setup needToResetAlignment using rising edge of register 22
	//	// (i.e., force synchronization of ROC clock with 40MHz system clock)
	//	__COUT_INFO__ << "......... setup to synchronize ROC clock with 40 MHz clock edge"
	//	               << __E__;
	//	this->writeRegister(22, 0);
	//	this->writeRegister(22, 1);
	//
	//	__COUT_INFO__ << "........."
	//	               << " Set delay = " << delay_ << ", readback = " <<
	// this->readDelay()
	//	               << " ... " << __E__;
	//
	//	this->writeDelay(delay_);
	//
	//	__FE_COUT__ << "Debugging ROC-DCS" << __E__;
	//
	//	unsigned int val;
	//
	//	// read 6 should read back 0x12fc
	//	for(int i = 0; i < 1; i++)
	//	{
	//		val = this->readRegister(6);
	//
	//		//__COUT_INFO__ << i << " read register 6 = " << val << __E__;
	//		if(val != 4860)
	//		{
	//			__FE_SS__ << "Bad read not 4860! val = " << val << __E__;
	//			__FE_SS_THROW__;
	//		}
	//
	//		val = this->readDelay();
	//		//__COUT_INFO__ << i << " read register 7 = " << val << __E__;
	//		if(val != delay_)
	//		{
	//			__FE_SS__ << "Bad read not " << delay_ << "! val = " << val << __E__;
	//			__FE_SS_THROW__;
	//		}
	//	}
	//
	//	if(0)  // random intense check
	//	{
	//		highRateCheck();
	//	}
	//
	//	__COUT_INFO__"......... reset DTC link loss counter ... " << __E__;
	//	resetDTCLinkLossCounter();
}
catch(const std::runtime_error& e)
{
	__FE_COUT__ << "Error caught: " << e.what() << __E__;
	throw;
}
catch(...)
{
	__FE_SS__ << "Unknown error caught. Check printouts!" << __E__;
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

//==============================================================================
void ROCCoreVInterface::halt(void)
{
	if(emulatorWorkLoopRunning_)
	{
		__FE_COUT__ << "Halting and attempting to exit emulator workloop..." << __E__;
		ROCCoreVInterface::emulatorWorkLoopExit_ = true;
	}
}  // end halt()

//==============================================================================
void ROCCoreVInterface::pause(void) {}

//==============================================================================
void ROCCoreVInterface::resume(void) {}

//==============================================================================
void ROCCoreVInterface::start(std::string)  // runNumber)
{
}

//==============================================================================
void ROCCoreVInterface::stop(void) {}

//==============================================================================
bool ROCCoreVInterface::running(void) { return false; }
