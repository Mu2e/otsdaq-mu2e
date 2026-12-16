#include <iostream>
#include <set>
#include "otsdaq-mu2e/FEInterfaces/CAPTANSignalGenerator.h"
#include "otsdaq/Macros/CoutMacros.h"
#include "otsdaq/Macros/InterfacePluginMacros.h"
#include "otsdaq/MessageFacility/MessageFacility.h"

using namespace ots;

#undef __MF_SUBJECT__
#define __MF_SUBJECT__ "FE-CAPTANSignalGenerator"

//==============================================================================
CAPTANSignalGenerator::CAPTANSignalGenerator(
    const std::string&       interfaceUID,
    const ConfigurationTree& theXDAQContextConfigTree,
    const std::string&       interfaceConfigurationPath)
    : Socket(theXDAQContextConfigTree.getNode(interfaceConfigurationPath)
                 .getNode("HostIPAddress")
                 .getValue<std::string>(),
             theXDAQContextConfigTree.getNode(interfaceConfigurationPath)
                 .getNode("HostPort")
                 .getValue<unsigned int>())
    , FEVInterface(interfaceUID, theXDAQContextConfigTree, interfaceConfigurationPath)
    , OtsUDPHardware(theXDAQContextConfigTree.getNode(interfaceConfigurationPath)
                         .getNode("InterfaceIPAddress")
                         .getValue<std::string>(),
                     theXDAQContextConfigTree.getNode(interfaceConfigurationPath)
                         .getNode("InterfacePort")
                         .getValue<unsigned int>())
    , OtsUDPFirmwareDataGen(theXDAQContextConfigTree.getNode(interfaceConfigurationPath)
                                .getNode("FirmwareVersion")
                                .getValue<unsigned int>())
{
	/*
	// registration of FEMacro 'varTest2' generated, Oct-11-2018 02:28:57, by
	// 'admin' using MacroMaker.
	registerFEMacroFunction(
	    "varTest2",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::varTest2),         // feMacroFunction
	    std::vector<std::string>{"myOtherArg"},        // namesOfInputArgs
	    std::vector<std::string>{"myArg", "outArg1"},  // namesOfOutputArgs
	    1);                                            // requiredUserPermissions

	// registration of FEMacro 'varTest' generated, Oct-11-2018 11:36:28, by
	// 'admin' using MacroMaker.
	registerFEMacroFunction(
	    "varTest",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::varTest),          // feMacroFunction
	    std::vector<std::string>{"myOtherArg"},        // namesOfInputArgs
	    std::vector<std::string>{"myArg", "outArg1"},  // namesOfOutputArgs
	    1);                                            // requiredUserPermissions
	*/
	registerFEMacroFunction(
	    "Get Status",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::getStatus),  // feMacroFunction
	    std::vector<std::string>{},              // namesOfInputArgs
	    std::vector<std::string>{"Oscillator Done",
	                             "Clock Source",
	                             "PLL 0 Loss Lock Count",
	                             "PLL 1 Loss Lock Count",
	                             "Seconds Alive"},  // namesOfOutputArgs
	    1,                                          // requiredUserPermissions
	    "*",
	    "Reads the RTF status registers. "
	    "'Oscillator Done' is 1 when the oscillator programming is done. "
	    "'Clock Source' is 0 for the local oscillator and 1 for the CFO 40 MHz clock. "
	    "The PLL loss lock counts are the loss-of-lock events of PLL 0 and PLL 1. "
	    "'Seconds Alive' is the uptime since the FPGA was configured "
	    "(on the test-stand firmware this register is at a different address).");

	registerFEMacroFunction(
	    "Get Firmware Version",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::getFirmwareVersion),    // feMacroFunction
	    std::vector<std::string>{},                         // namesOfInputArgs
	    std::vector<std::string>{"Firmware Version Date"},  // namesOfOutputArgs
	    1,                                                  // requiredUserPermissions
	    "*",
	    "Get RTF firmware version.");

	registerFEMacroFunction(
	    "Get Pulse Period",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::getPulsePeriod),   // feMacroFunction
	    std::vector<std::string>{},                    // namesOfInputArgs
	    std::vector<std::string>{"Pulse Period (us)",  // namesOfOutputArgs
	                             "Low Pulse Width (Clock Cycle := 10 ns)"},
	    1,  // requiredUserPermissions
	    "*",
	    "Returns the clock period of the pulse trigger in microseconds. "
	    "The 'Low Pulse Width' is the number of clock cycles the trigger stays low. "
	    "The amount of time the pulse is high is hard coded in firmware (10 clock "
	    "cycles). "
	    "Only active on the test-stand firmware, not on the production (MC2) firmware.");

	registerFEMacroFunction(
	    "Get Manual Mode",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::getManualMode),  // feMacroFunction
	    std::vector<std::string>{},                  // namesOfInputArgs
	    std::vector<std::string>{"Manual Mode"},     // namesOfOutputArgs
	    1,                                           // requiredUserPermissions
	    "*",
	    "Reads the mode of the pulse generator. "
	    "When mode = 0, the RTF runs auto (free-running) pulses. "
	    "When mode = 1, the RTF is in manual mode and pulses only on a trigger "
	    "(such as a burst count write). "
	    "Only active on the test-stand firmware, not on the production (MC2) firmware.");

	registerFEMacroFunction(
	    "Set Manual Mode",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::setManualMode),  // feMacroFunction
	    std::vector<std::string>{"Manual Mode"},     // namesOfInputArgs
	    std::vector<std::string>{},                  // namesOfOutputArgs
	    1,                                           // requiredUserPermissions
	    "*",
	    "Sets the mode of the pulse generator. "
	    "When mode = 0, the RTF runs auto (free-running) pulses. "
	    "When mode = 1, the RTF is in manual mode and pulses only on a trigger "
	    "(such as a burst count write). "
	    "Only active on the test-stand firmware, not on the production (MC2) firmware.");

	registerFEMacroFunction(
	    "Set Burst Mode",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::setupBurstMode),  // feMacroFunction
	    std::vector<std::string>{"Burst Count"},      // namesOfInputArgs
	    std::vector<std::string>{},                   // namesOfOutputArgs
	    1,                                            // requiredUserPermissions
	    "*",
	    "Sets manual mode to 1 and writes the burst count, which fires a burst of "
	    "that many pulses (0 to 2147483647). "
	    "Set manual mode to 0 to run continuous pulses again. "
	    "Only active on the test-stand firmware, not on the production (MC2) firmware.");

	registerFEMacroFunction(
	    "Set Pulse Period",  // feMacroName
	    static_cast<FEVInterface::frontEndMacroFunction_t>(
	        &CAPTANSignalGenerator::setPulsePeriod),  // feMacroFunction
	    std::vector<std::string>{"Trigger Period (s, ms, us, ns, and clocks allowed) "
	                             "[clocks := 10ns]"},  // namesOfInputArgs
	    std::vector<std::string>{},                    // namesOfOutputArgs
	    1,                                             // requiredUserPermissions
	    "*",
	    "Sets the pulse generator’s trigger period. "
	    "Only active on the test-stand firmware, not on the production (MC2) firmware.");

	universalAddressSize_ = 8;
	universalDataSize_    = 8;
}

//==============================================================================
CAPTANSignalGenerator::~CAPTANSignalGenerator(void) {}

//==============================================================================
void CAPTANSignalGenerator::configure(void)
{
	//	unsigned int i = VStateMachine::getIterationIndex();
	//	unsigned int j = VStateMachine::getSubIterationIndex();
	//	if(i == 0 && j < 5)
	//		VStateMachine::indicateSubIterationWork();
	//	else if(i < 10)
	//		VStateMachine::indicateIterationWork();
	//
	//
	//	__FE_COUTV__(VStateMachine::getSubIterationIndex());
	//	__FE_COUTV__(VStateMachine::getSubIterationWork());
	//	__FE_COUTV__(VStateMachine::getIterationIndex());
	//	__FE_COUTV__(VStateMachine::getIterationWork());
	//
	//
	//	return;

	__FE_COUT__ << "configure" << __E__;
	__FE_COUT__ << "Clearing receive socket buffer: " << OtsUDPHardware::clearReadSocket()
	            << " packets cleared." << __E__;

	std::string sendBuffer;
	std::string recvBuffer;
	uint64_t    readQuadWord;

	__FE_COUT__
	    << "Configuration Path Table: "
	    << theXDAQContextConfigTree_.getNode(theConfigurationPath_).getTableName() << "-v"
	    << theXDAQContextConfigTree_.getNode(theConfigurationPath_).getTableVersion()
	    << __E__;

	__FE_COUT__ << "Interface name: "
	            << theXDAQContextConfigTree_.getNode(theConfigurationPath_) << __E__;

	__FE_COUT__ << "Configured Firmware Version: "
	            << theXDAQContextConfigTree_.getNode(theConfigurationPath_)
	                   .getNode("FirmwareVersion")
	                   .getValue<unsigned int>()
	            << __E__;

	__FE_COUT__ << "Setting Destination IP: "
	            << theXDAQContextConfigTree_.getNode(theConfigurationPath_)
	                   .getNode("StreamToIPAddress")
	                   .getValue<std::string>()
	            << __E__;
	__FE_COUT__ << "And Destination Port: "
	            << theXDAQContextConfigTree_.getNode(theConfigurationPath_)
	                   .getNode("StreamToPort")
	                   .getValue<unsigned int>()
	            << __E__;

	OtsUDPFirmwareCore::setDataDestination(
	    sendBuffer,
	    theXDAQContextConfigTree_.getNode(theConfigurationPath_)
	        .getNode("StreamToIPAddress")
	        .getValue<std::string>(),
	    theXDAQContextConfigTree_.getNode(theConfigurationPath_)
	        .getNode("StreamToPort")
	        .getValue<uint64_t>());
	OtsUDPHardware::write(sendBuffer);

	__FE_COUT__ << "Reading back burst dest MAC/IP/Port: " << __E__;

	OtsUDPFirmwareCore::readDataDestinationMAC(sendBuffer);
	OtsUDPHardware::read(sendBuffer, readQuadWord);

	OtsUDPFirmwareCore::readDataDestinationIP(sendBuffer);
	OtsUDPHardware::read(sendBuffer, readQuadWord);

	OtsUDPFirmwareCore::readDataDestinationPort(sendBuffer);
	OtsUDPHardware::read(sendBuffer, readQuadWord);

	OtsUDPFirmwareCore::readControlDestinationPort(sendBuffer);
	OtsUDPHardware::read(sendBuffer, readQuadWord);

	// Run Configure Sequence Commands
	FEVInterface::runSequenceOfCommands("LinkToConfigureSequence");

	// read the firmware version once per Configure: it is recorded with each run
	//	(getRunConditions), and the read checks that the RTF answers
	firmwareVersionWord_     = readRegister(RTF_Register::FirmwareVersion);
	firmwareVersionWordRead_ = true;
	__FE_COUT_INFO__ << "RTF firmware version: "
	                 << formatFirmwareVersion(firmwareVersionWord_) << " (0x" << std::hex
	                 << firmwareVersionWord_ << std::dec << ")" << __E__;

	__FE_COUT__ << "Done with ots Template configuring." << __E__;
}

//==============================================================================
// void CAPTANSignalGenerator::configureDetector(const DACStream& theDACStream)
//{
//	__FE_COUT__ << "\tconfigureDetector" << __E__;
//}

//==============================================================================
void CAPTANSignalGenerator::halt(void)
{
	__FE_COUT__ << "\tHalt" << __E__;
	stop();
}

//==============================================================================
void CAPTANSignalGenerator::pause(void)
{
	__FE_COUT__ << "\tPause" << __E__;
	stop();
}

//==============================================================================
void CAPTANSignalGenerator::resume(void)
{
	__FE_COUT__ << "\tResume" << __E__;
	start("");
}

//==============================================================================
void CAPTANSignalGenerator::start(std::string)  // runNumber)
{
	__FE_COUT__ << "\tStart" << __E__;

	//		unsigned int i = VStateMachine::getIterationIndex();
	//		unsigned int j = VStateMachine::getSubIterationIndex();
	//		if(i == 0 && j < 5)
	//			VStateMachine::indicateSubIterationWork();
	//		else if(i < 10)
	//			VStateMachine::indicateIterationWork();
	//
	//
	//		__FE_COUTV__(VStateMachine::getSubIterationIndex());
	//		__FE_COUTV__(VStateMachine::getSubIterationWork());
	//		__FE_COUTV__(VStateMachine::getIterationIndex());
	//		__FE_COUTV__(VStateMachine::getIterationWork());
	//
	//
	//		return;

	// Run Start Sequence Commands
	FEVInterface::runSequenceOfCommands("LinkToStartSequence");

	std::string sendBuffer;
	OtsUDPFirmwareCore::startBurst(sendBuffer);
	OtsUDPHardware::write(sendBuffer);
}

//==============================================================================
void CAPTANSignalGenerator::stop(void)
{
	__FE_COUT__ << "\tStop" << __E__;

	int numberOfCAPTANPulses =
	    getConfigurationManager()
	        ->getNode("/Mu2eGlobalsTable/SyncDemoConfig/NumberOfCAPTANPulses")
	        .getValue<unsigned int>();
	__FE_COUTV__(numberOfCAPTANPulses);

	if(numberOfCAPTANPulses == 0)
	{
		return;
	}

	int stopIndex = getIterationIndex();

	if(stopIndex > numberOfCAPTANPulses)
	{
		__FE_COUT_INFO__ << " loopback DONE" << __E__;

		// Run Stop Sequence Commands

		FEVInterface::runSequenceOfCommands("LinkToStopSequence");

		std::string sendBuffer;
		OtsUDPFirmwareCore::stopBurst(sendBuffer);
		OtsUDPHardware::write(sendBuffer);

		return;
	}

	// Generated Macro Name:	CAPTAN_OnePulse
	// Macro Notes:
	// Generated Time: 		Dec-10-2018 03:44:58
	// Paste this whole file into an interface to transfer Macro functionality.
	{
		char* address = new char[universalAddressSize_]{
		    0};  //create address buffer of interface size and init to all 0
		char* data = new char[universalDataSize_]{
		    0};                 //create data buffer of interface size and init to all 0
		uint64_t macroAddress;  // create macro address buffer (size 8 bytes)
		uint64_t macroData;     // create macro address buffer (size 8 bytes)
		std::map<std::string /*arg name*/, uint64_t /*arg val*/>
		    macroArgs;  // create map from arg name to 64-bit number

		// command-#0: Write(0x1001 /*address*/,0x1 /*data*/);
		macroAddress = 0x1001;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		macroData = 0x1;
		memcpy(data, &macroData, 8);  // copy macro data to buffer
		universalWrite(address, data);

		delete[] address;  // free the memory
		delete[] data;     // free the memory
	}

	indicateIterationWork();
	return;
}

//==============================================================================
bool CAPTANSignalGenerator::running(void)
{
	__FE_COUT__ << "\tRunning" << __E__;

	//__SS__ << "?" << __E__; //test exceptions during running
	//__SS_THROW__;

	int state = -1;
	while(WorkLoop::continueWorkLoop_)
	{
		// while running
		// play with the LEDs at address 0x1003

		++state;
		if(state < 8)
			sleep(1);
		else
			break;
	}

	//		//example!
	//		//play with array of 8 LEDs at address 0x1003

	//
	//	bool flashLEDsWhileRunning = false;
	//	if(flashLEDsWhileRunning)
	//	{
	//		std::string writeBuffer;
	//		int state = -1;
	//		while(WorkLoop::continueWorkLoop_)
	//		{
	//			//while running
	//			//play with the LEDs at address 0x1003
	//
	//			++state;
	//			if(state < 8)
	//			{
	//				writeBuffer.resize(0);
	//				OtsUDPFirmwareCore::write(writeBuffer,
	// 0x1003,1<<state);
	//				OtsUDPHardware::write(writeBuffer);
	//			}
	//			else if(state%2 == 1 && state < 11)
	//			{
	//				writeBuffer.resize(0);
	//				OtsUDPFirmwareCore::write(writeBuffer, 0x1003,
	// 0xFF); 				OtsUDPHardware::write(writeBuffer);
	//			}
	//			else if(state%2 == 0 && state < 11)
	//			{
	//				writeBuffer.resize(0);
	//				OtsUDPFirmwareCore::write(writeBuffer,
	// 0x1003,0); 				OtsUDPHardware::write(writeBuffer);
	//			}
	//			else
	//				state = -1;
	//
	//			sleep(1);
	//		}
	//	}

	return false;
}

//==============================================================================
// NOTE: buffer for address must be at least size universalAddressSize_
// NOTE: buffer for returnValue must be max UDP size to handle return
// possibility
void ots::CAPTANSignalGenerator::universalRead(char* address, char* returnValue)
{
	__FE_COUT__ << "address size " << universalAddressSize_ << __E__;

	__FE_COUT__ << "Request: ";
	for(unsigned int i = 0; i < universalAddressSize_; ++i)
		printf("%2.2X", (unsigned char)address[i]);
	std::cout << __E__;

	std::string readBuffer, sendBuffer;
	OtsUDPFirmwareCore::readAdvanced(sendBuffer, address, 1 /*size*/);

	OtsUDPHardware::read(sendBuffer, readBuffer);  // data reply

	__FE_COUT__ << "Result SIZE: " << readBuffer.size() << __E__;
	std::memcpy(returnValue, readBuffer.substr(2).c_str(), universalDataSize_);

}  // end universalRead()

//==============================================================================
// NOTE: buffer for address must be at least size universalAddressSize_
// NOTE: buffer for writeValue must be at least size universalDataSize_
void ots::CAPTANSignalGenerator::universalWrite(char* address, char* writeValue)
{
	__FE_COUT__ << "address size " << universalAddressSize_ << __E__;
	__FE_COUT__ << "data size " << universalDataSize_ << __E__;
	__FE_COUT__ << "Sending: ";
	for(unsigned int i = 0; i < universalAddressSize_; ++i)
		printf("%2.2X", (unsigned char)address[i]);
	std::cout << __E__;

	std::string sendBuffer;
	OtsUDPFirmwareCore::writeAdvanced(sendBuffer, address, writeValue, 1 /*size*/);
	OtsUDPHardware::write(sendBuffer);  // data request
}  // end universalWrite()

//==============================================================================
// readRegister
//	read one 64-bit RTF register through the OEI protocol
uint64_t ots::CAPTANSignalGenerator::readRegister(uint64_t registerAddress)
{
	char*       address = new char[universalAddressSize_]{0};
	std::string readBuffer, sendBuffer;

	memcpy(address, &registerAddress, sizeof(registerAddress));

	OtsUDPFirmwareCore::readAdvanced(sendBuffer, address, 1 /*size*/);
	OtsUDPHardware::read(sendBuffer, readBuffer);  // data reply

	uint64_t registerValue;
	memcpy(&registerValue, readBuffer.substr(2).data(), universalDataSize_);

	delete[] address;  // free the memory
	return registerValue;
}  // end readRegister()

//==============================================================================
void ots::CAPTANSignalGenerator::getStatus(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;

	uint64_t oscillatorDone = readRegister(RTF_Register::OscillatorDone) & 0x1;
	uint64_t clockSource    = readRegister(RTF_Register::ClockSource) & 0x1;
	uint64_t pllZeroLossLockCount =
	    readRegister(RTF_Register::Pll0LossLockCounter) & 0xFFFF;
	uint64_t pllOneLossLockCount =
	    readRegister(RTF_Register::Pll1LossLockCounter) & 0xFFFF;
	uint64_t secondsAlive = readRegister(RTF_Register::SecondsAlive) & 0xFFFFFFFF;

	__FE_COUTV__(oscillatorDone);
	__FE_COUTV__(clockSource);
	__FE_COUTV__(pllZeroLossLockCount);
	__FE_COUTV__(pllOneLossLockCount);
	__FE_COUTV__(secondsAlive);

	__SET_ARG_OUT__("Oscillator Done", oscillatorDone);
	__SET_ARG_OUT__("Clock Source", clockSource);
	__SET_ARG_OUT__("PLL 0 Loss Lock Count", pllZeroLossLockCount);
	__SET_ARG_OUT__("PLL 1 Loss Lock Count", pllOneLossLockCount);
	__SET_ARG_OUT__("Seconds Alive", secondsAlive);
}  // end getStatus()

//==============================================================================
void ots::CAPTANSignalGenerator::getFirmwareVersion(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	firmwareVersionWord_     = readRegister(RTF_Register::FirmwareVersion);
	firmwareVersionWordRead_ = true;

	std::string firmwareVersion = formatFirmwareVersionDate(firmwareVersionWord_);
	__FE_COUTV__(firmwareVersion);
	__SET_ARG_OUT__("Firmware Version Date", firmwareVersion);
}  // end getFirmwareVersion()

//==============================================================================
// formatFirmwareVersion
//	RTF_VERSION is a 60-bit BCD word YYYY_MM_DD_HH_VVV_L_T:
//	[59:44] year, [43:36] month, [35:28] day, [27:20] hour,
//	[19:8] version (minute and sub-version), [7:4] letter, [3:0] tail (F = production MC2 build).
//	Returns the form used in the RTF documentation, e.g. 2026_12_02_14_23_1_B_F
std::string ots::CAPTANSignalGenerator::formatFirmwareVersion(
    uint64_t firmwareVersionWord) const
{
	std::stringstream ss;
	ss << std::hex << std::uppercase << std::setfill('0') << std::setw(4)
	   << ((firmwareVersionWord >> 44) & 0xFFFF) << "_" << std::setw(2)
	   << ((firmwareVersionWord >> 36) & 0xFF) << "_" << std::setw(2)
	   << ((firmwareVersionWord >> 28) & 0xFF) << "_" << std::setw(2)
	   << ((firmwareVersionWord >> 20) & 0xFF) << "_" << std::setw(2)
	   << ((firmwareVersionWord >> 12) & 0xFF) << "_" << std::setw(1)
	   << ((firmwareVersionWord >> 8) & 0xF) << "_" << ((firmwareVersionWord >> 4) & 0xF)
	   << "_" << (firmwareVersionWord & 0xF);
	return ss.str();
}  // end formatFirmwareVersion()

//==============================================================================
// formatFirmwareVersionDate
//	the readable form of the FE macro, e.g. RTF-Dec/02/2026  14:23.1bf  raw-data: 0x2026120214231bf
std::string ots::CAPTANSignalGenerator::formatFirmwareVersionDate(
    uint64_t firmwareVersionWord) const
{
	const std::vector<std::string> monthNames = {"Jan",
	                                             "Feb",
	                                             "Mar",
	                                             "Apr",
	                                             "May",
	                                             "Jun",
	                                             "Jul",
	                                             "Aug",
	                                             "Sep",
	                                             "Oct",
	                                             "Nov",
	                                             "Dec"};

	uint64_t    yearHex    = (firmwareVersionWord >> 44) & 0xFFFF;
	uint64_t    monthHex   = (firmwareVersionWord >> 36) & 0xFF;
	uint64_t    monthIndex = ((monthHex & 0xF0) >> 4) * 10 + (monthHex & 0x0F);
	uint64_t    dayHex     = (firmwareVersionWord >> 28) & 0xFF;
	uint64_t    hourHex    = (firmwareVersionWord >> 20) & 0xFF;
	uint64_t    versionHex = (firmwareVersionWord >> 8) & 0xFFF;
	uint64_t    letterHex  = (firmwareVersionWord >> 4) & 0xF;
	uint64_t    tailHex    = firmwareVersionWord & 0xF;
	std::string monthName =
	    (monthIndex >= 1 && monthIndex <= 12) ? monthNames[monthIndex - 1] : "???";

	std::stringstream ss;
	ss << "RTF-";
	ss << monthName << "/";
	ss << std::hex << std::setfill('0') << std::setw(2) << dayHex << "/";
	ss << std::hex << yearHex << "  ";
	ss << std::hex << hourHex << ":" << std::setw(2) << (versionHex >> 4) << "."
	   << (versionHex & 0xF) << letterHex << tailHex << "  ";
	ss << "raw-data: 0x" << std::hex << firmwareVersionWord;
	return ss.str();
}  // end formatFirmwareVersionDate()

//==============================================================================
// getRunConditions
//	recorded with each run by the Gateway's Run Info plugin at Start
//	(GetRunConditions over Gateway UDP shows them). Production (MC2) register layout:
//	firmware version (read at Configure), clock source and time alive (read now).
std::string ots::CAPTANSignalGenerator::getRunConditions(void)
{
	if(!firmwareVersionWordRead_)  // not configured yet: read it now
	{
		firmwareVersionWord_     = readRegister(RTF_Register::FirmwareVersion);
		firmwareVersionWordRead_ = true;
	}
	uint64_t clockSource  = readRegister(RTF_Register::ClockSource) & 0x1;
	uint64_t secondsAlive = readRegister(RTF_Register::SecondsAlive) & 0xFFFFFFFF;

	std::stringstream timeAlive;
	timeAlive << secondsAlive << " s (" << secondsAlive / 86400 << "d "
	          << std::setfill('0') << std::setw(2) << (secondsAlive % 86400) / 3600 << ":"
	          << std::setw(2) << (secondsAlive % 3600) / 60 << ":" << std::setw(2)
	          << secondsAlive % 60 << ")";

	std::stringstream ss;
	ss << "{\"firmwareVersion\": \"" << formatFirmwareVersion(firmwareVersionWord_)
	   << "\", \"clockSource\": \"" << (clockSource ? "CFO 40 MHz" : "local oscillator")
	   << "\", \"timeAlive\": \"" << timeAlive.str() << "\"}";
	return ss.str();
}  // end getRunConditions()

//==============================================================================
void ots::CAPTANSignalGenerator::getPulsePeriod(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	char*       address = new char[universalAddressSize_]{0};
	std::string readBuffer, sendBuffer;

	uint64_t macroAddress = RTF_Register::LowPulseWidth;
	memcpy(address, &macroAddress, sizeof(macroAddress));

	OtsUDPFirmwareCore::readAdvanced(sendBuffer, address, 1 /*size*/);
	OtsUDPHardware::read(sendBuffer, readBuffer);  // data reply

	uint64_t lowPulseWidth;
	memcpy(&lowPulseWidth, readBuffer.substr(2).data(), universalDataSize_);
	__FE_COUT__ << "Low Pulse Width " << lowPulseWidth
	            << " clock cycles (clock cycle := 10 ns)" << __E__;

	uint64_t scaleMicrosecond = 1000;
	uint64_t highPulseWidth   = 10;
	uint64_t clockPeriod_     = 10;
	uint64_t pulsePeriod =
	    (lowPulseWidth + highPulseWidth) * clockPeriod_ / scaleMicrosecond;
	__FE_COUT__ << "Pulse Period = " << lowPulseWidth << " us" << __E__;

	__SET_ARG_OUT__("Pulse Period (us)", pulsePeriod);
	__SET_ARG_OUT__("Low Pulse Width (Clock Cycle := 10 ns)", lowPulseWidth);

	delete[] address;  // free the memory
}  // end getPulsePeriod()

//==============================================================================
void ots::CAPTANSignalGenerator::setPulsePeriod(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	std::string pulsePeriod = __GET_ARG_IN__(
	    "Trigger Period (s, ms, us, ns, and clocks allowed) [clocks := 10ns]",
	    std::string);

	__FE_COUTV__(pulsePeriod);
	bool   foundUnits = false;
	size_t i;
	for(i = 0; i < pulsePeriod.size(); ++i)
		if(pulsePeriod[i] == 's' || pulsePeriod[i] == 'm' || pulsePeriod[i] == 'u' ||
		   pulsePeriod[i] == 'n' || pulsePeriod[i] == 'c')
		{
			foundUnits = true;
			break;
		}

	if(!foundUnits)
	{
		__FE_SS__
		    << "No units were found in the input parameters 'Fixed-width Event Window "
		       "Duration' value: "
		    << pulsePeriod
		    << ". Please use units when specifying event window duration (s, ms, us, ns, "
		       "and clocks are allowed). For example '1.7us' or '1675ns' would be valid."
		    << __E__;
		__FE_SS_THROW__;
	}

	std::string pulsePeriodSplitNumber = pulsePeriod.substr(0, i);
	std::string pulsePeriodSplitUnits  = pulsePeriod.substr(i);
	__FE_COUTV__(pulsePeriodSplitNumber);
	__FE_COUTV__(pulsePeriodSplitUnits);

	//copied from CFO_Compiler.cpp::transcribeInstructions() [L494]
	uint64_t value;
	if(!StringMacros::getNumber(pulsePeriodSplitNumber, value))
	{
		__FE_SS__ << "The duration parameter value '" << pulsePeriodSplitNumber << " "
		          << pulsePeriodSplitUnits << "' is not a valid number. "
		          << "Use 0x### to indicate hex and b### to indicate binary; otherwise, "
		             "decimal is inferred."
		          << __E__;
		__FE_SS_THROW__;
	}

	//test floating point in case integer conversion dropped something
	double timeValue = strtod(pulsePeriodSplitNumber.c_str(), 0);
	__FE_COUTV__(timeValue);
	if(timeValue < value)
		timeValue = value;

	const uint64_t FPGAClock_ = 10;  //period of FPGA clock in ns
	__FE_COUTV__(FPGAClock_);
	__FE_COUTV__(value);
	__FE_COUTV__(timeValue);

	uint64_t pulsePeriodInClocks;

	if(pulsePeriodSplitUnits == "s")  // Wait wanted in seconds
		pulsePeriodInClocks = timeValue * 1e9 / FPGAClock_;
	else if(pulsePeriodSplitUnits == "ms")  // Wait wanted in milliseconds
		pulsePeriodInClocks = timeValue * 1e6 / FPGAClock_;
	else if(pulsePeriodSplitUnits == "us")  // Wait wanted in microseconds
		pulsePeriodInClocks = timeValue * 1e3 / FPGAClock_;
	else if(pulsePeriodSplitUnits == "ns")  // Wait wanted in nanoseconds
	{
		if((value % FPGAClock_) != 0)
		{
			__FE_SS__ << "FPGA can only wait in multiples of " << FPGAClock_
			          << " ns: the input event duration value '" << value
			          << "' yields a remainder of " << (value % FPGAClock_) << __E__;
			__FE_SS_THROW__;
		}
		pulsePeriodInClocks = value / FPGAClock_;
	}
	else if(pulsePeriodSplitUnits == "clocks")  // Wait wanted in FPGA clocks
		pulsePeriodInClocks = value;
	else  //impossible
	{
		__FE_SS__ << "The event duration input parameter is missing a valid unit type "
		             "after parameter: "
		          << pulsePeriodSplitUnits
		          << ". Accepted unit types are clocks, ns, us, ms, and s." << __E__;
		__FE_SS_THROW__;
	}

	__FE_COUTV__(pulsePeriodInClocks);
	if(pulsePeriodInClocks < 11)
	{
		__FE_SS__ << "The event duration input parameter can not evaluate to less than "
		             "11 clocks (110ns). The input value '"
		          << pulsePeriodSplitNumber << " " << pulsePeriodSplitUnits
		          << "' evaluates to " << pulsePeriodInClocks << "clocks < 110." << __E__;
		__FE_SS_THROW__;
	}

	uint64_t highPulseWidth = 10;
	pulsePeriodInClocks =
	    pulsePeriodInClocks - highPulseWidth;  // offset for when trigger is high

	if(pulsePeriodInClocks > 0xFFFFFFFF)  // LOW_PULSE_WIDTH is a 32-bit register
	{
		__FE_SS__ << "The pulse period evaluates to " << pulsePeriodInClocks
		          << " low pulse clocks, which does not fit in the 32-bit low pulse "
		             "width register."
		          << __E__;
		__FE_SS_THROW__;
	}

	char*       address = new char[universalAddressSize_]{0};
	char*       data    = new char[universalDataSize_]{0};
	std::string sendBuffer;

	uint64_t macroAddress = RTF_Register::LowPulseWidth;
	memcpy(address, &macroAddress, sizeof(macroAddress));

	__FE_COUT__ << "Sending: ";
	for(unsigned int i = 0; i < universalAddressSize_; ++i)
		printf("%2.2X", (unsigned char)address[i]);
	std::cout << __E__;

	memcpy(data, &pulsePeriodInClocks, 8);
	OtsUDPFirmwareCore::writeAdvanced(sendBuffer, address, data, 1 /*size*/);
	OtsUDPHardware::write(sendBuffer);  // data request

	delete[] address;  // free the memory
	delete[] data;     // free the memory
}  // end setPulsePeriod()

//==============================================================================
void ots::CAPTANSignalGenerator::setupBurstMode(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint64_t totalPulses = __GET_ARG_IN__("Burst Count", uint64_t);
	if(totalPulses > 0x7FFFFFFF)  // PULSE_COUNT is a 32-bit signed register
	{
		__FE_SS__ << "The Burst Count " << totalPulses
		          << " does not fit in the 32-bit signed pulse count register (maximum "
		          << 0x7FFFFFFF << ")." << __E__;
		__FE_SS_THROW__;
	}

	char*       address = new char[universalAddressSize_]{0};
	char*       data    = new char[universalDataSize_]{0};
	std::string sendBuffer;

	uint64_t mode = 1;
	setManualMode(mode);

	uint64_t macroAddress = RTF_Register::PulseCount;
	memcpy(address, &macroAddress, sizeof(macroAddress));

	memcpy(data, &totalPulses, universalDataSize_);

	OtsUDPFirmwareCore::writeAdvanced(sendBuffer, address, data, 1 /*size*/);
	OtsUDPHardware::write(sendBuffer);  // data request

	delete[] address;  // free the memory
	delete[] data;     // free the memory
}  // end setupBurstMode()

//==============================================================================
void ots::CAPTANSignalGenerator::getManualMode(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	char*       address = new char[universalAddressSize_]{0};
	std::string readBuffer, sendBuffer;

	uint64_t macroAddress = RTF_Register::ManualMode;
	memcpy(address, &macroAddress, sizeof(macroAddress));

	OtsUDPFirmwareCore::readAdvanced(sendBuffer, address, 1 /*size*/);
	OtsUDPHardware::read(sendBuffer, readBuffer);  // data reply

	__FE_COUT__ << "Result SIZE: " << readBuffer.size() << __E__;

	uint64_t macroData;
	memcpy(&macroData, readBuffer.substr(2).data(), universalDataSize_);

	__SET_ARG_OUT__("Manual Mode", macroData);

	delete[] address;  // free the memory
}  // end getManualMode()

//==============================================================================
void ots::CAPTANSignalGenerator::setManualMode(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	uint64_t manualMode = __GET_ARG_IN__("Manual Mode", uint64_t);

	if(manualMode != 0 && manualMode != 1)
	{
		__FE_SS__ << "Manual Mode must be 0 or 1 to be a valid input parameter. "
		             "Mode' value: "
		          << manualMode << __E__;
		__FE_SS_THROW__;
	}

	setManualMode(manualMode);
}  // end setManualMode()

//==============================================================================
void ots::CAPTANSignalGenerator::setManualMode(uint64_t manualMode)
{
	char*       address = new char[universalAddressSize_]{0};
	char*       data    = new char[universalDataSize_]{0};
	std::string sendBuffer;

	uint64_t macroAddress = RTF_Register::ManualMode;
	memcpy(address, &macroAddress, universalAddressSize_);
	memcpy(data, &manualMode, universalDataSize_);

	OtsUDPFirmwareCore::writeAdvanced(sendBuffer, address, data, 1 /*size*/);
	OtsUDPHardware::write(sendBuffer);  // data request
}  // end setManualMode()

//==============================================================================
// varTest
//	FEMacro 'varTest' generated, Oct-11-2018 11:36:28, by 'admin' using
// MacroMaker. 	Macro Notes: This is a great test!
void CAPTANSignalGenerator::varTest(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	// macro commands section
	{
		char* address = new char[universalAddressSize_]{
		    0};  //create address buffer of interface size and init to all 0
		char* data = new char[universalDataSize_]{
		    0};                 //create data buffer of interface size and init to all 0
		uint64_t macroAddress;  // create macro address buffer (size 8 bytes)
		//uint64_t macroData;     // create macro address buffer (size 8 bytes)
		std::map<std::string /*arg name*/, uint64_t /*arg val*/>
		    macroArgs;  // create map from arg name to 64-bit number

		// command-#0: Read(0x1002 /*address*/,myArg /*data*/);
		macroAddress = 0x1002;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		universalRead(address, data);
		memcpy(&macroArgs["myArg"], data, 8);  // copy buffer to argument map
		__SET_ARG_OUT__("myArg",
		                macroArgs["myArg"]);  // update output argument result

		// command-#1: Read(0x1001 /*address*/,data);
		macroAddress = 0x1001;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		universalRead(address, data);
		memcpy(&macroArgs["outArg1"], data, 8);  // copy buffer to argument map
		__SET_ARG_OUT__("outArg1",
		                macroArgs["outArg1"]);  // update output argument result

		// command-#2: Write(0x1002 /*address*/,myOtherArg /*data*/);
		macroAddress = 0x1002;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		macroArgs["myOtherArg"] =
		    __GET_ARG_IN__("myOtherArg", uint64_t);  // initialize from input
		                                             // arguments	//get macro
		                                             // data argument
		memcpy(data, &macroArgs["myOtherArg"],
		       8);  // copy macro data argument to buffer
		universalWrite(address, data);

		// command-#3: Write(0x1001 /*address*/,myArg /*data*/);
		macroAddress = 0x1001;
		memcpy(address,
		       &macroAddress,
		       8);  // copy macro address to buffer	//get macro data argument
		memcpy(data, &macroArgs["myArg"], 8);  // copy macro data argument to buffer
		universalWrite(address, data);

		// command-#4: delay(4000);
		__FE_COUT__ << "Sleeping for... " << 4000 << " milliseconds " << __E__;
		usleep(4000 * 1000 /* microseconds */);

		delete[] address;  // free the memory
		delete[] data;     // free the memory
	}

	for(auto& argOut : argsOut)
		__FE_COUT__ << argOut.first << ": " << argOut.second << __E__;

}  // end varTest()

//==============================================================================
// varTest2
//	FEMacro 'varTest2' generated, Oct-11-2018 02:28:57, by 'admin' using
// MacroMaker. 	Macro Notes: [Modified 14:28 10/11/2018] This is a great test!
void CAPTANSignalGenerator::varTest2(__ARGS__)
{
	__FE_COUT__ << "# of input args = " << argsIn.size() << __E__;
	__FE_COUT__ << "# of output args = " << argsOut.size() << __E__;
	for(auto& argIn : argsIn)
		__FE_COUT__ << argIn.first << ": " << argIn.second << __E__;

	// macro commands section
	{
		char* address = new char[universalAddressSize_]{
		    0};  //create address buffer of interface size and init to all 0
		char* data = new char[universalDataSize_]{
		    0};                 //create data buffer of interface size and init to all 0
		uint64_t macroAddress;  // create macro address buffer (size 8 bytes)
		//uint64_t macroData;     // create macro address buffer (size 8 bytes)
		std::map<std::string /*arg name*/, uint64_t /*arg val*/>
		    macroArgs;  // create map from arg name to 64-bit number

		// command-#0: Read(0x1002 /*address*/,myArg /*data*/);
		macroAddress = 0x1002;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		universalRead(address, data);
		memcpy(&macroArgs["myArg"], data, 8);  // copy buffer to argument map
		__SET_ARG_OUT__("myArg",
		                macroArgs["myArg"]);  // update output argument result

		// command-#1: Read(0x1001 /*address*/,data);
		macroAddress = 0x1001;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		universalRead(address, data);
		memcpy(&macroArgs["outArg1"], data, 8);  // copy buffer to argument map
		__SET_ARG_OUT__("outArg1",
		                macroArgs["outArg1"]);  // update output argument result

		// command-#2: Write(0x1002 /*address*/,myOtherArg /*data*/);
		macroAddress = 0x1002;
		memcpy(address, &macroAddress, 8);  // copy macro address to buffer
		macroArgs["myOtherArg"] =
		    __GET_ARG_IN__("myOtherArg", uint64_t);  // initialize from input
		                                             // arguments	//get macro
		                                             // data argument
		memcpy(data, &macroArgs["myOtherArg"],
		       8);  // copy macro data argument to buffer
		universalWrite(address, data);

		// command-#3: Write(0x1001 /*address*/,myArg /*data*/);
		macroAddress = 0x1001;
		memcpy(address,
		       &macroAddress,
		       8);  // copy macro address to buffer	//get macro data argument
		memcpy(data, &macroArgs["myArg"], 8);  // copy macro data argument to buffer
		universalWrite(address, data);

		// command-#4: delay(4000);
		__FE_COUT__ << "Sleeping for... " << 4000 << " milliseconds " << __E__;
		usleep(4000 * 1000 /* microseconds */);

		delete[] address;  // free the memory
		delete[] data;     // free the memory
	}

	for(auto& argOut : argsOut)
		__FE_COUT__ << argOut.first << ": " << argOut.second << __E__;

}  // end varTest2()

DEFINE_OTS_INTERFACE(CAPTANSignalGenerator)
