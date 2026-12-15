#ifndef _ots_CAPTANSignalGenerator_h_
#define _ots_CAPTANSignalGenerator_h_

#include "otsdaq-components/DAQHardware/OtsUDPFirmwareDataGen.h"
#include "otsdaq-components/DAQHardware/OtsUDPHardware.h"
#include "otsdaq/FECore/FEVInterface.h"

#include <string>

namespace ots
{
class CAPTANSignalGenerator : public FEVInterface,
                              public OtsUDPHardware,
                              public OtsUDPFirmwareDataGen
{
  public:
	CAPTANSignalGenerator(const std::string&       interfaceUID,
	                      const ConfigurationTree& theXDAQContextConfigTree,
	                      const std::string&       interfaceConfigurationPath);
	virtual ~CAPTANSignalGenerator(void);

	// state machine
	//----------------
	void configure(void) override;
	void halt(void) override;
	void pause(void) override;
	void resume(void) override;
	void start(std::string runNumber) override;
	void stop(void) override;
	bool running(void) override;

	virtual void universalRead(char* address, char* readValue) override;
	std::string  getRunConditions(void) override;  ///< RTF firmware version, clock source, time alive
	virtual void universalWrite(char* address, char* writeValue) override;

	void getStatus(__ARGS__);
	void getFirmwareVersion(__ARGS__);
	void getPulsePeriod(__ARGS__);
	void setPulsePeriod(__ARGS__);
	void getManualMode(__ARGS__);
	void setManualMode(__ARGS__);
	void setManualMode(uint64_t manualMode);
	void setupBurstMode(__ARGS__);

  private:
	uint64_t    readRegister(uint64_t registerAddress);
	std::string formatFirmwareVersion(uint64_t firmwareVersionWord) const;
	std::string formatFirmwareVersionDate(uint64_t firmwareVersionWord) const;

	uint64_t firmwareVersionWord_     = 0;      ///< RTF_VERSION read at Configure
	bool     firmwareVersionWordRead_ = false;  ///< true once RTF_VERSION was read

	// Registers of the RTF firmware, from RTF_Register_Map.md (TDAQFirmware repository, RTF/docs),
	//	production (MC2) build. The OEI protocol decodes only the low 8 address bits;
	//	reads of unmapped addresses return 0 and writes to them are ignored.
	//	The pulse generator registers (ManualMode, PulseCount, LowPulseWidth) are inactive
	//	on the production build; they act on the test-stand (HEERC) build.
	//	On the test-stand build SecondsAlive moves to 0x24 (0x20 becomes the LVDS select).
	enum RTF_Register : uint64_t
	{
		FirmwareVersion     = 0x00,  // R   60-bit BCD word YYYY_MM_DD_HH_VVV_L_T
		OscillatorDone      = 0x04,  // R   bit 0: 1 = oscillator programming done
		ManualMode          = 0x08,  // RW  bit 0: 0 = auto (free-running), 1 = manual (external trigger)
		PulseCount          = 0x0C,  // RW  32-bit signed burst size, a write also fires a burst
		LowPulseWidth       = 0x10,  // RW  32-bit low pulse width in counts (10 ns per count)
		ClockSource         = 0x14,  // R   bit 0: 0 = local oscillator, 1 = CFO 40 MHz
		Pll0LossLockCounter = 0x18,  // R   16-bit loss-of-lock counter, PLL 0
		Pll1LossLockCounter = 0x1C,  // R   16-bit loss-of-lock counter, PLL 1
		SecondsAlive        = 0x20,  // R   32-bit uptime in seconds
	};

  public:  // FEMacro 'varTest' generated, Oct-11-2018 11:36:28, by 'admin' using
	       // MacroMaker.
	void varTest(__ARGS__);

  public:  // FEMacro 'varTest2' generated, Oct-11-2018 02:28:57, by 'admin' using
	       // MacroMaker.
	void varTest2(__ARGS__);
};

}  // namespace ots

#endif
