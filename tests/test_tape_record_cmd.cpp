// Tests of the SCSI tape commands on record-structured images
#include "test.h"
#include "mem_tape_stream.h"
#include "scsi_stubs.h"
#include "BlueSCSI_tape_record_cmd.h"
#include <string.h>
#include <initializer_list>

#include <scsi2sd.h>
extern "C" {
#include <scsi.h>
}

struct Drive
{
    MemTapeStream stream;
    TapeRecordImage tape;
    TapeRecordDrive drive;
    S2S_TargetCfg cfg;

    explicit Drive(TapeImageFormat format, bool variable = true, uint32_t block_length = 512)
    {
        tape.init(format, true, 0);
        drive.tape = &tape;
        drive.stream = &stream;
        drive.writable = true;
        drive.variable = variable;
        drive.block_length = block_length;
        memset(&cfg, 0, sizeof(cfg));
        cfg.deviceType = S2S_CFG_SEQUENTIAL;
        memset(&scsiDev.targets[0], 0, sizeof(scsiDev.targets[0]));
        scsiDev.target = &scsiDev.targets[0];
        scsiDev.target->cfg = &cfg;
        scsiDev.boardCfg.flags = S2S_CFG_ENABLE_PARITY;
    }

    // Run a command; data the host sends comes from `out`. Returns whether
    // the command was handled.
    int run(std::initializer_list<uint8_t> cdb, const std::vector<uint8_t> &out = {})
    {
        resetScsiStubs();
        g_data_out = out;
        memset(scsiDev.cdb, 0, sizeof(scsiDev.cdb));
        int i = 0;
        for (uint8_t b : cdb) scsiDev.cdb[i++] = b;
        memset(&scsiDev.target->sense, 0, sizeof(scsiDev.target->sense));
        scsiDev.phase = COMMAND;
        scsiDev.status = GOOD;
        scsiDev.dataLen = 0;
        int handled = scsiTapeRecordCommand(drive);
        if (scsiDev.phase == DATA_IN)
        {
            // Data the command left in the buffer for the data phase
            g_data_in.insert(g_data_in.end(), scsiDev.data, scsiDev.data + scsiDev.dataLen);
            scsiDev.status = GOOD;
            scsiDev.phase = STATUS;
        }
        return handled;
    }

    int read(uint32_t len, bool fixed = false, bool sili = false)
    {
        return run({0x08, (uint8_t)((fixed ? 1 : 0) | (sili ? 2 : 0)), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len, 0});
    }

    int write(const std::vector<uint8_t> &data, uint32_t len, bool fixed = false)
    {
        return run({0x0A, (uint8_t)(fixed ? 1 : 0), (uint8_t)(len >> 16), (uint8_t)(len >> 8), (uint8_t)len, 0}, data);
    }

    int writeRecord(uint32_t len, uint8_t tag)
    {
        std::vector<uint8_t> data;
        appendData(data, len, tag);
        return write(data, len);
    }

    int filemarks(uint32_t n) { return run({0x10, 0, (uint8_t)(n >> 16), (uint8_t)(n >> 8), (uint8_t)n, 0}); }

    int space(uint8_t code, int32_t count)
    {
        uint32_t c = (uint32_t)count & 0xFFFFFF;
        return run({0x11, code, (uint8_t)(c >> 16), (uint8_t)(c >> 8), (uint8_t)c, 0});
    }

    int rewind() { return run({0x01, 0, 0, 0, 0, 0}); }

    uint8_t status() const { return scsiDev.status; }
    uint8_t key() const { return scsiDev.target->sense.code; }
    uint16_t asc() const { return scsiDev.target->sense.asc; }
    int32_t info() const { return (int32_t)scsiDev.target->sense.info; }
    bool filemark() const { return scsiDev.target->sense.filemark; }
    bool eom() const { return scsiDev.target->sense.eom; }
    bool ili() const { return scsiDev.target->sense.ili; }
};

static std::vector<uint8_t> dataOf(uint32_t len, uint8_t tag)
{
    std::vector<uint8_t> v;
    appendData(v, len, tag);
    return v;
}

TEST(cmd_variable_records_round_trip)
{
    Drive d(TAPE_FORMAT_TAP);
    CHECK(d.writeRecord(80, 1));
    CHECK_EQ(d.status(), GOOD);
    CHECK(d.writeRecord(8192, 2));
    CHECK(d.filemarks(1));
    CHECK_EQ(d.status(), GOOD);
    CHECK(d.rewind());

    // Shorter record than requested: data and ILI with a positive residue
    d.read(65535);
    CHECK(g_data_in == dataOf(80, 1));
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK_EQ(d.key(), NO_SENSE);
    CHECK(d.ili());
    CHECK_EQ(d.info(), 65535 - 80);

    // SILI suppresses the incorrect length report
    d.read(65535, false, true);
    CHECK(g_data_in == dataOf(8192, 2));
    CHECK_EQ(d.status(), GOOD);

    d.read(100);
    CHECK(g_data_in.empty());
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK_EQ(d.key(), NO_SENSE);
    CHECK(d.filemark());
    CHECK_EQ(d.asc(), FILEMARK_DETECTED);
    CHECK_EQ(d.info(), 100);

    d.read(100);
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK_EQ(d.key(), BLANK_CHECK);
    CHECK_EQ(d.asc(), END_OF_DATA_DETECTED);
    CHECK(!d.eom());
}

TEST(cmd_exact_length_read_is_good)
{
    Drive d(TAPE_FORMAT_TPC);
    d.writeRecord(80, 1);
    d.rewind();
    d.read(80);
    CHECK_EQ(d.status(), GOOD);
    CHECK(g_data_in == dataOf(80, 1));
}

TEST(cmd_overlength_record_reports_negative_residue)
{
    Drive d(TAPE_FORMAT_TAP);
    d.writeRecord(80, 1);
    d.writeRecord(20, 2);
    d.rewind();

    d.read(10);
    CHECK(g_data_in == dataOf(10, 1));
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK(d.ili());
    CHECK_EQ(d.info(), -70);

    // The head moved behind the whole record.
    d.read(20);
    CHECK(g_data_in == dataOf(20, 2));
    CHECK_EQ(d.status(), GOOD);
}

TEST(cmd_records_larger_than_the_buffer)
{
    Drive d(TAPE_FORMAT_TAP);
    const uint32_t len = 200000;
    CHECK(d.writeRecord(len, 7));
    CHECK_EQ(d.status(), GOOD);
    d.rewind();
    d.read(len);
    CHECK_EQ(d.status(), GOOD);
    CHECK(g_data_in == dataOf(len, 7));
}

TEST(cmd_fixed_block_mode)
{
    Drive d(TAPE_FORMAT_TAP, false, 512);
    std::vector<uint8_t> data;
    for (int i = 0; i < 3; i++) appendData(data, 512, i);
    d.write(data, 3, true);
    CHECK_EQ(d.status(), GOOD);
    d.filemarks(1);
    d.rewind();

    d.read(5, true);
    CHECK(g_data_in == data);
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK(d.filemark());
    CHECK_EQ(d.info(), 2);
}

TEST(cmd_fixed_block_mode_spans_buffer)
{
    Drive d(TAPE_FORMAT_TPC, false, 8192);
    std::vector<uint8_t> data;
    for (int i = 0; i < 20; i++) appendData(data, 8192, i);
    d.write(data, 20, true);
    CHECK_EQ(d.status(), GOOD);
    CHECK_EQ(d.tape.blockNumber(), 20);
    d.rewind();
    d.read(20, true);
    CHECK_EQ(d.status(), GOOD);
    CHECK(g_data_in == data);
}

TEST(cmd_fixed_read_of_wrong_length_record)
{
    Drive d(TAPE_FORMAT_TAP, false, 512);
    d.drive.variable = true;
    d.writeRecord(512, 1);
    d.writeRecord(100, 2);
    d.drive.variable = false;
    d.rewind();
    d.read(4, true);
    CHECK(g_data_in == dataOf(512, 1));
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK(d.ili());
    CHECK_EQ(d.info(), 3);
}

TEST(cmd_fixed_bit_in_variable_mode_is_illegal)
{
    Drive d(TAPE_FORMAT_TAP, true);
    d.read(1, true);
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
    d.write(dataOf(512, 1), 1, true);
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
    CHECK(d.stream.bytes.empty());
}

TEST(cmd_sili_with_fixed_is_illegal)
{
    Drive d(TAPE_FORMAT_TAP, false);
    d.read(1, true, true);
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
}

TEST(cmd_zero_length_transfers)
{
    Drive d(TAPE_FORMAT_TAP);
    d.read(0);
    CHECK_EQ(d.status(), GOOD);
    d.write({}, 0);
    CHECK_EQ(d.status(), GOOD);
    CHECK(d.stream.bytes.empty());
}

TEST(cmd_write_protected)
{
    Drive d(TAPE_FORMAT_TAP);
    d.drive.writable = false;
    d.writeRecord(10, 1);
    CHECK_EQ(d.key(), DATA_PROTECT);
    CHECK_EQ(d.asc(), WRITE_PROTECTED);
    d.filemarks(1);
    CHECK_EQ(d.key(), DATA_PROTECT);
    d.run({0x19, 0, 0, 0, 0, 0});
    CHECK_EQ(d.key(), DATA_PROTECT);
    CHECK(d.stream.bytes.empty());
}

TEST(cmd_capacity_overflow)
{
    Drive d(TAPE_FORMAT_TAP);
    d.tape.setCapacity(100);
    d.writeRecord(50, 1);
    CHECK_EQ(d.status(), GOOD);
    d.writeRecord(50, 2);
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK_EQ(d.key(), VOLUME_OVERFLOW);
    CHECK(d.eom());
    CHECK_EQ(d.info(), 50);
    CHECK_EQ(d.stream.bytes.size(), 58);
    d.filemarks(11);
    CHECK_EQ(d.key(), VOLUME_OVERFLOW);
    CHECK_EQ(d.stream.bytes.size(), 58);
}

TEST(cmd_tpc_record_length_limit)
{
    Drive d(TAPE_FORMAT_TPC);
    d.writeRecord(0xFFFF, 1);
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
    CHECK_EQ(d.asc(), INVALID_FIELD_IN_CDB);
    CHECK(d.stream.bytes.empty());
}

TEST(cmd_write_in_the_middle_cuts_the_tape)
{
    Drive d(TAPE_FORMAT_TAP);
    for (int i = 0; i < 3; i++) d.writeRecord(10, i);
    d.filemarks(1);
    d.rewind();
    d.space(0, 1);
    d.writeRecord(7, 9);
    d.rewind();
    d.read(100);
    CHECK(g_data_in == dataOf(10, 0));
    d.read(100);
    CHECK(g_data_in == dataOf(7, 9));
    d.read(100);
    CHECK_EQ(d.key(), BLANK_CHECK);
}

TEST(cmd_space_blocks_and_filemarks)
{
    Drive d(TAPE_FORMAT_TAP);
    for (int i = 0; i < 3; i++) d.writeRecord(10, i);
    d.filemarks(1);
    for (int i = 0; i < 3; i++) d.writeRecord(10, i);
    d.filemarks(1);
    d.rewind();

    d.space(0, 5);
    CHECK_EQ(d.status(), CHECK_CONDITION);
    CHECK_EQ(d.key(), NO_SENSE);
    CHECK(d.filemark());
    CHECK_EQ(d.info(), 2);
    CHECK_EQ(d.tape.blockNumber(), 4);

    // The filemark just passed stops reverse spacing at once.
    d.space(0, -5);
    CHECK(d.filemark());
    CHECK_EQ(d.info(), -5);
    CHECK_EQ(d.tape.blockNumber(), 3);

    d.space(0, -5);
    CHECK_EQ(d.key(), NO_SENSE);
    CHECK(d.eom());
    CHECK_EQ(d.asc(), BEGINNING_OF_PARTITION_MEDIUM_DETECTED);
    CHECK_EQ(d.info(), -2);
    CHECK_EQ(d.tape.blockNumber(), 0);

    d.space(1, 2);
    CHECK_EQ(d.status(), GOOD);
    CHECK_EQ(d.tape.blockNumber(), 8);

    d.space(1, 1);
    CHECK_EQ(d.key(), BLANK_CHECK);
    CHECK_EQ(d.info(), 1);

    d.space(1, -1);
    CHECK_EQ(d.status(), GOOD);
    CHECK_EQ(d.tape.blockNumber(), 7);

    d.space(0, 0);
    CHECK_EQ(d.status(), GOOD);

    d.space(4, 1); // setmarks
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
}

TEST(cmd_space_to_end_of_data_and_append)
{
    Drive d(TAPE_FORMAT_TPC);
    d.writeRecord(10, 1);
    d.filemarks(2);
    d.rewind();
    d.space(3, 0);
    CHECK_EQ(d.status(), GOOD);
    CHECK_EQ(d.tape.blockNumber(), 3);

    // Append behind the two filemarks the way a host adds a tape file:
    // back over the last one, then write.
    d.space(1, -1);
    d.writeRecord(5, 2);
    d.filemarks(2);
    d.rewind();
    d.space(1, 1);
    d.read(100);
    CHECK(g_data_in == dataOf(5, 2));
}

TEST(cmd_verify_spaces_over_blocks)
{
    Drive d(TAPE_FORMAT_TAP);
    d.writeRecord(10, 1);
    d.filemarks(1);
    d.rewind();
    d.run({0x13, 0, 0, 0, 10, 0});
    CHECK_EQ(d.status(), GOOD);
    CHECK_EQ(d.tape.blockNumber(), 1);
    d.run({0x13, 0, 0, 0, 10, 0});
    CHECK(d.filemark());
    d.run({0x13, 2, 0, 0, 10, 0});
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
}

TEST(cmd_erase_cuts_at_head)
{
    Drive d(TAPE_FORMAT_TAP);
    for (int i = 0; i < 3; i++) d.writeRecord(10, i);
    d.rewind();
    d.space(0, 1);
    d.run({0x19, 1, 0, 0, 0, 0});
    CHECK_EQ(d.status(), GOOD);
    CHECK_EQ(d.stream.bytes.size(), 18);
}

TEST(cmd_read_block_limits)
{
    Drive tap(TAPE_FORMAT_TAP);
    tap.run({0x05, 0, 0, 0, 0, 0});
    std::vector<uint8_t> want = {0, 0xFF, 0xFF, 0xFF, 0, 1};
    CHECK(g_data_in == want);

    Drive tpc(TAPE_FORMAT_TPC);
    tpc.run({0x05, 0, 0, 0, 0, 0});
    want = {0, 0x00, 0xFF, 0xFE, 0, 1};
    CHECK(g_data_in == want);
}

TEST(cmd_read_position_and_locate)
{
    Drive d(TAPE_FORMAT_TAP);
    d.run({0x34, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(g_data_in.size(), 20);
    CHECK_EQ(g_data_in[0], 0x80);

    d.writeRecord(10, 1);
    d.filemarks(1);
    d.writeRecord(10, 2);
    d.run({0x34, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(g_data_in[0], 0);
    CHECK_EQ(g_data_in[7], 3);
    CHECK_EQ(g_data_in[11], 3);

    d.run({0x2B, 0, 0, 0, 0, 0, 2, 0, 0, 0});
    CHECK_EQ(d.status(), GOOD);
    d.read(100);
    CHECK(g_data_in == dataOf(10, 2));

    d.run({0x2B, 0, 0, 0, 0, 0, 9, 0, 0, 0});
    CHECK_EQ(d.key(), BLANK_CHECK);
    CHECK_EQ(d.tape.blockNumber(), 3);
}

TEST(cmd_end_of_partition_at_capacity)
{
    Drive d(TAPE_FORMAT_TAP);
    d.tape.setCapacity(18);
    d.writeRecord(10, 1);
    d.run({0x34, 0, 0, 0, 0, 0, 0, 0, 0, 0});
    CHECK_EQ(g_data_in[0], 0x40);
}

TEST(cmd_copy_is_refused)
{
    Drive d(TAPE_FORMAT_TAP);
    CHECK(d.run({0x18, 0, 0, 0, 16, 0}));
    CHECK_EQ(d.key(), ILLEGAL_REQUEST);
}

TEST(cmd_other_commands_are_not_handled)
{
    Drive d(TAPE_FORMAT_TAP);
    CHECK(!d.run({0x12, 0, 0, 0, 36, 0})); // INQUIRY
    CHECK(!d.run({0x1A, 0, 0, 0, 36, 0})); // MODE SENSE
    CHECK(!d.run({0x00, 0, 0, 0, 0, 0}));  // TEST UNIT READY
}

TEST(cmd_parity_error_discards_the_record)
{
    Drive d(TAPE_FORMAT_TAP);
    d.writeRecord(10, 1);
    resetScsiStubs();
    g_parity_error = true;
    std::vector<uint8_t> data = dataOf(10, 2);
    memset(scsiDev.cdb, 0, sizeof(scsiDev.cdb));
    uint8_t cdb[] = {0x0A, 0, 0, 0, 10, 0};
    memcpy(scsiDev.cdb, cdb, sizeof(cdb));
    g_data_out = data;
    g_parity_error = true;
    scsiTapeRecordCommand(d.drive);
    CHECK_EQ(scsiDev.target->sense.code, ABORTED_COMMAND);
    CHECK_EQ(d.stream.bytes.size(), 18);
    CHECK_EQ(d.tape.blockNumber(), 1);
}

TEST(cmd_writes_are_flushed)
{
    Drive d(TAPE_FORMAT_TAP);
    d.writeRecord(10, 1);
    CHECK_EQ(d.stream.flushes, 1);
    d.filemarks(0);
    CHECK_EQ(d.stream.flushes, 2);
    d.filemarks(1);
    CHECK_EQ(d.stream.flushes, 3);
    d.run({0x19, 0, 0, 0, 0, 0});
    CHECK_EQ(d.stream.flushes, 4);
}
