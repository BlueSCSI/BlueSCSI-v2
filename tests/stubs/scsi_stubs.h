// SCSI bus stand-ins for the host-side tests: data the target sends goes to
// g_data_in, data the target receives comes from g_data_out.
#ifndef SCSI_STUBS_H
#define SCSI_STUBS_H

#include <stdint.h>
#include <vector>

extern std::vector<uint8_t> g_data_in;
extern std::vector<uint8_t> g_data_out;
extern size_t g_data_out_pos;
extern bool g_parity_error;

void resetScsiStubs();

#endif
