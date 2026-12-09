#ifndef DATAFRAME_H_INCLUDED
#define DATAFRAME_H_INCLUDED

#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>

#include <CAENDigitizerType.h>

#include "Utils.h"
#include "DataFrameBuilderPHA.h"
#include "DataFrameBuilderPSD.h"

// Everything the unpackers need in order to walk through one channel aggregate.
// It is derived from the data format word and is therefore recomputed only when
// a board actually sends a different format word.
struct DataLayout {

  // 32 bit: a record length of N x 8 samples (x725/x730, N up to 16383)
  // does not fit 16 bits.
  uint32_t evtSize    = 0;      // event size, in 32 bit words
  uint32_t numSamples = 0;      // total number of samples of the trace

  bool dualTrace      = false;  // two analog traces interleaved in one word pair
  bool hasTrace       = false;
  bool hasTS          = false;  // the time stamp word is present
  bool hasEnergy      = false;  // DPP-PHA energy word is present
  bool hasCharge      = false;  // DPP-PSD charge word is present
  bool hasExtras      = false;  // the extra word is present in the event
  bool hasChannelBit  = false;  // odd/even channel of the couple is in the TS word
  bool extrasConfig   = false;  // the extras format is selected by the format word
  uint8_t extrasMode  = 0;      // meaning of the extra word (0,1,2,4,5,7)
  // x720 DPP-PSD: the extra word holds the extended time stamp only when the
  // format word's EET bit (22, set by 0x1n80 bit 7) is set; otherwise it is
  // the baseline [11:0] and the memory-full flag [15] (UM4855 p.95).
  bool extendedTSWord = false;
  // Dual trace: the even (low) sample is trace 2 and the odd (high) one trace
  // 1. x720: the baseline and the input (UM4855 p.95). x725/x730 DPP-PHA:
  // analog probe 2 and 1, against UM5678 rev5 p.109, as a V1725SD (AMC
  // firmware 139.137) sends them.
  bool dualSwap       = false;
  // Trace 1 / trace 2 samples are two's complement: x725/x730 DPP-PHA analog
  // probe 1 RC-CR or RC-CR2, probe 2 Threshold or Trapezoid-Baseline.
  bool signed1        = false;
  bool signed2        = false;
  // Which list of EXTRAS flag bits the PHA energy word carries:
  // 1 = x725/x730 (UM5678 rev5 p.110), 2 = x724/x781/x782 (UM6769 rev4 p.111).
  uint8_t phaFlags    = 0;

  BitRange fmtTS     { 0, 30 };
  BitRange fmtExtras { 0, 31 };
  BitRange fmtSample { 0, 13 };
  BitRange fmtDP1    { 14, 14 };
  BitRange fmtDP2    { 15, 15 };

  int tsBits = 31;              // width of the time stamp field, cached

  // Bits a working board never sets in an event word. They are the handle on
  // uninitialised board memory: a digitizer that ships a channel aggregate
  // whose payload was never written returns random words, and random words
  // light these up. Zero means "no check is known for this family", in which
  // case nothing is ever rejected. See RUReader::UnpackPHA.
  uint32_t resTS     = 0;
  uint32_t resEnergy = 0;
};

class DataFrame {

public:

  DataFrame( ) = default;
  DataFrame( CAEN_DGTZ_DPPFirmware_t dppType, std::string dgtzName );

  void Build( );

  // False when the board name is not one of the families the builders know
  // about: in that case every map is empty and nothing can be decoded.
  bool IsSupported( ) const { return fBuilder && !fFlags.empty( ) && !fFormats.empty( ); }

  const std::string& Name( ) const { return fDgtzName; }

  // The channel aggregate size sits in the first word of the channel aggregate,
  // i.e. before the data format word, so it is available without SetDataFormat.
  const BitRange& SizeFormat( ) const { return fSizeFormat; }

  // Returns true if the format word differed from the previous one and the
  // layout had to be recomputed.
  bool SetDataFormat( uint32_t form );

  bool FormatSet( ) const { return fFormatSet; }
  const DataLayout& Layout( ) const { return fLayout; }

private:

  void ResolveLayout( );

  bool     Enabled  ( const std::string& key ) const;  // bit set in the data format word
  bool     HasConfig( const std::string& key ) const;
  uint32_t Config   ( const std::string& key ) const;  // field of the data format word
  bool     HasFormat( const std::string& key ) const;
  BitRange Format   ( const std::string& key, BitRange fallback ) const;

  // Shared, so that copying a DataFrame around cannot leave a dangling builder
  // behind. The old code leaked the raw pointer on purpose to avoid exactly that.
  std::shared_ptr<DataFrameBuilder> fBuilder;

  int fNumSamples = 0;
  std::map<std::string, int>      fFlags;
  std::map<std::string, BitRange> fConfigs;
  std::map<std::string, BitRange> fFormats;

  CAEN_DGTZ_DPPFirmware_t fDppType = CAEN_DGTZ_NotDPPFirmware;

  uint32_t fDataFormat = 0;
  bool     fFormatSet  = false;

  BitRange fSizeFormat { 0, 31 };

  std::string fDgtzName;

  DataLayout fLayout;

};

#endif // DATAFRAME_H_INCLUDED
