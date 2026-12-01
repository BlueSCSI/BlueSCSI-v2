// SCSI bus stand-ins for the host-side tests
#include "scsi_stubs.h"
#include <string.h>
#include <scsiPhy.h>

#include <scsi2sd.h>
extern "C" {
#include <scsi.h>
}

ScsiDevice scsiDev;

std::vector<uint8_t> g_data_in;
std::vector<uint8_t> g_data_out;
size_t g_data_out_pos;
bool g_parity_error;

static int g_bus_phase = -1;

void resetScsiStubs()
{
    g_data_in.clear();
    g_data_out.clear();
    g_data_out_pos = 0;
    g_parity_error = false;
    g_bus_phase = -1;
}

extern "C" void scsiEnterPhase(int phase)
{
    g_bus_phase = phase;
}

extern "C" void scsiWrite(const uint8_t *data, uint32_t count)
{
    if (g_bus_phase != DATA_IN) abort();
    g_data_in.insert(g_data_in.end(), data, data + count);
}

extern "C" void scsiRead(uint8_t *data, uint32_t count, int *parityError)
{
    if (g_bus_phase != DATA_OUT) abort();
    for (uint32_t i = 0; i < count; i++)
    {
        data[i] = (g_data_out_pos < g_data_out.size()) ? g_data_out[g_data_out_pos] : 0;
        g_data_out_pos++;
    }
    *parityError = g_parity_error;
}
