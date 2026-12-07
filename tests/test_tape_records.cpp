// Tests of the record-structured tape image formats
#include "test.h"
#include "mem_tape_stream.h"

static TapeRecordImage makeTape(TapeImageFormat format, bool pad = true, uint64_t capacity = 0)
{
    TapeRecordImage t;
    t.init(format, pad, capacity);
    return t;
}

static bool writeRecord(TapeRecordImage &t, MemTapeStream &s, uint32_t len, uint8_t tag)
{
    std::vector<uint8_t> data;
    appendData(data, len, tag);
    uint64_t pos;
    if (t.beginRecord(s, len, &pos) != TAPE_OK) return false;
    if (!s.write(pos, data.data(), len)) return false;
    return t.endRecord(s, len) == TAPE_OK;
}

// True when the record at the head has the given length and contents
static bool nextIs(TapeRecordImage &t, MemTapeStream &s, uint32_t len, uint8_t tag)
{
    TapeRecord rec;
    if (t.next(s, rec) != TAPE_OK || rec.length != len) return false;
    std::vector<uint8_t> got(len), want;
    appendData(want, len, tag);
    return s.read(rec.data_pos, got.data(), len) && got == want;
}

TEST(tap_writes_simh_layout)
{
    MemTapeStream s;
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    CHECK(writeRecord(t, s, 3, 0x10));
    CHECK_EQ(t.writeFilemark(s), TAPE_OK);
    CHECK(writeRecord(t, s, 4, 0x20));

    std::vector<uint8_t> want;
    tapRecord(want, 3, 0x10);
    tapFilemark(want);
    tapRecord(want, 4, 0x20);
    CHECK(s.bytes == want);
    CHECK_EQ(t.blockNumber(), 3);
}

TEST(tpc_writes_tpc_layout)
{
    MemTapeStream s;
    TapeRecordImage t = makeTape(TAPE_FORMAT_TPC);
    CHECK(writeRecord(t, s, 5, 0x10));
    CHECK_EQ(t.writeFilemark(s), TAPE_OK);
    CHECK(writeRecord(t, s, 2, 0x20));

    std::vector<uint8_t> want;
    tpcRecord(want, 5, 0x10);
    tpcFilemark(want);
    tpcRecord(want, 2, 0x20);
    CHECK(s.bytes == want);
}

TEST(tap_reads_records_filemarks_and_eod)
{
    std::vector<uint8_t> img;
    tapRecord(img, 80, 1);
    tapRecord(img, 7, 2);
    tapFilemark(img);
    tapRecord(img, 512, 3);
    tapFilemark(img);
    tapFilemark(img);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;

    CHECK(nextIs(t, s, 80, 1));
    CHECK(nextIs(t, s, 7, 2));
    CHECK_EQ(t.next(s, rec), TAPE_FILEMARK);
    CHECK(nextIs(t, s, 512, 3));
    CHECK_EQ(t.next(s, rec), TAPE_FILEMARK);
    CHECK_EQ(t.next(s, rec), TAPE_FILEMARK);
    CHECK_EQ(t.blockNumber(), 6);
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
    CHECK_EQ(t.blockNumber(), 6);
    CHECK_EQ(t.headPosition(), img.size());
}

TEST(tap_moves_backwards)
{
    std::vector<uint8_t> img;
    tapRecord(img, 80, 1);
    tapFilemark(img);
    tapRecord(img, 7, 2);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;
    CHECK_EQ(t.spaceToEOD(s), TAPE_OK);
    CHECK_EQ(t.blockNumber(), 3);

    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 7);
    CHECK_EQ(t.previous(s, rec), TAPE_FILEMARK);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 80);
    CHECK(t.atBOT());
    CHECK_EQ(t.previous(s, rec), TAPE_BOT);
    CHECK_EQ(t.blockNumber(), 0);
}

TEST(tap_skips_erase_gaps_and_stops_at_eom_marker)
{
    std::vector<uint8_t> img;
    tapRecord(img, 10, 1);
    appendLE32(img, 0xFFFEFFFF);
    appendLE32(img, 0xFFFEFFFF);
    tapFilemark(img);
    appendLE32(img, 0xFFFFFFFF);
    tapRecord(img, 10, 9); // behind end of medium, never read
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;

    CHECK(nextIs(t, s, 10, 1));
    CHECK_EQ(t.next(s, rec), TAPE_FILEMARK);
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
    CHECK_EQ(t.previous(s, rec), TAPE_FILEMARK);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 10);
}

TEST(tap_reports_bad_records)
{
    std::vector<uint8_t> img;
    tapRecord(img, 6, 1, true, 8);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;
    CHECK_EQ(t.next(s, rec), TAPE_OK);
    CHECK(rec.bad);
    CHECK_EQ(rec.length, 6);
}

TEST(tap_reports_damaged_records)
{
    std::vector<uint8_t> img;
    tapRecord(img, 6, 1);
    img[img.size() - 4] = 7; // trailing length disagrees
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;
    CHECK_EQ(t.next(s, rec), TAPE_MEDIUM_ERROR);
    CHECK_EQ(t.blockNumber(), 0);

    std::vector<uint8_t> cut;
    tapRecord(cut, 100, 1);
    cut.resize(50);
    MemTapeStream s2(cut);
    TapeRecordImage t2 = makeTape(TAPE_FORMAT_TAP);
    CHECK_EQ(t2.next(s2, rec), TAPE_MEDIUM_ERROR);
}

TEST(tap_without_padding)
{
    std::vector<uint8_t> img;
    tapRecord(img, 3, 1, false);
    tapRecord(img, 5, 2, false);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP, false);
    TapeRecord rec;
    CHECK(nextIs(t, s, 3, 1));
    CHECK(nextIs(t, s, 5, 2));
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 5);
}

TEST(tpc_reads_and_moves_backwards)
{
    std::vector<uint8_t> img;
    tpcRecord(img, 80, 1);
    tpcRecord(img, 7, 2);
    tpcFilemark(img);
    tpcRecord(img, 9, 3);
    appendLE16(img, 0xFFFF);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TPC);
    TapeRecord rec;

    CHECK(nextIs(t, s, 80, 1));
    CHECK(nextIs(t, s, 7, 2));
    CHECK_EQ(t.next(s, rec), TAPE_FILEMARK);
    CHECK(nextIs(t, s, 9, 3));
    CHECK_EQ(t.next(s, rec), TAPE_EOD);

    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 9);
    CHECK_EQ(t.previous(s, rec), TAPE_FILEMARK);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 7);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 80);
    CHECK_EQ(t.previous(s, rec), TAPE_BOT);
}

TEST(tpc_last_record_without_padding_byte)
{
    std::vector<uint8_t> img;
    tpcRecord(img, 4, 1);
    tpcRecord(img, 3, 2, false);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TPC);
    TapeRecord rec;
    CHECK(nextIs(t, s, 4, 1));
    CHECK(nextIs(t, s, 3, 2));
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 3);
}

// A long TPC tape: backward motion and LOCATE find every object, both from
// the boundary cache and from checkpoints, without scanning from the
// beginning of the tape each time.
TEST(tpc_long_tape_positioning)
{
    const uint32_t objects = 5000;
    std::vector<uint8_t> img;
    for (uint32_t i = 0; i < objects; i++)
    {
        if (i % 100 == 99) tpcFilemark(img);
        else tpcRecord(img, 1 + i % 37, (uint8_t)i);
    }
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TPC);
    TapeRecord rec;

    CHECK_EQ(t.spaceToEOD(s), TAPE_OK);
    CHECK_EQ(t.blockNumber(), objects);

    // Walk all the way back; each step must land on the expected object.
    bool all_match = true;
    for (uint32_t i = objects; i-- > 0;)
    {
        TapeStatus st = t.previous(s, rec);
        bool fm = i % 100 == 99;
        if (fm ? st != TAPE_FILEMARK : (st != TAPE_OK || rec.length != 1 + i % 37) || t.blockNumber() != i)
        {
            all_match = false;
            break;
        }
    }
    CHECK(all_match);
    CHECK(t.atBOT());

    // Read forward to the middle, then step back once: one cache hit.
    CHECK_EQ(t.locate(s, 2501), TAPE_OK);
    s.reads = 0;
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 1 + 2500 % 37);
    CHECK_EQ(s.reads, 1);

    // LOCATE far backwards and forwards
    uint32_t targets[] = {17, 4999, 0, 1234, 1233, 5000, 3};
    for (uint32_t target : targets)
    {
        CHECK_EQ(t.locate(s, target), TAPE_OK);
        CHECK_EQ(t.blockNumber(), target);
        if (target < objects)
        {
            TapeStatus st = t.next(s, rec);
            if (target % 100 == 99) CHECK_EQ(st, TAPE_FILEMARK);
            else CHECK(st == TAPE_OK && rec.length == 1 + target % 37);
        }
    }
    CHECK_EQ(t.locate(s, objects + 1), TAPE_EOD);
    CHECK_EQ(t.blockNumber(), objects);
}

TEST(write_in_the_middle_cuts_the_tape)
{
    MemTapeStream s;
    TapeRecordImage t = makeTape(TAPE_FORMAT_TPC);
    TapeRecord rec;
    for (int i = 0; i < 40; i++) CHECK(writeRecord(t, s, 100 + i, i));
    t.rewind();
    uint32_t residual;
    CHECK_EQ(t.spaceRecords(s, 10, &residual), TAPE_OK);
    CHECK(writeRecord(t, s, 33, 0x77));
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
    CHECK_EQ(t.blockNumber(), 11);

    // Objects behind the cut are gone, also from the boundary cache.
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 33);
    CHECK_EQ(t.previous(s, rec), TAPE_OK);
    CHECK_EQ(rec.length, 109);
    t.rewind();
    CHECK_EQ(t.spaceToEOD(s), TAPE_OK);
    CHECK_EQ(t.blockNumber(), 11);
}

TEST(filemark_in_the_middle_cuts_the_tape)
{
    MemTapeStream s;
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;
    for (int i = 0; i < 5; i++) CHECK(writeRecord(t, s, 10, i));
    t.rewind();
    CHECK_EQ(t.next(s, rec), TAPE_OK);
    CHECK_EQ(t.writeFilemark(s), TAPE_OK);
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
    CHECK_EQ(s.bytes.size(), 18 + 4);
}

TEST(erase_cuts_the_tape)
{
    MemTapeStream s;
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    TapeRecord rec;
    for (int i = 0; i < 5; i++) CHECK(writeRecord(t, s, 10, i));
    t.rewind();
    CHECK_EQ(t.next(s, rec), TAPE_OK);
    CHECK_EQ(t.next(s, rec), TAPE_OK);
    CHECK_EQ(t.erase(s), TAPE_OK);
    CHECK_EQ(s.bytes.size(), 36);
    t.rewind();
    CHECK_EQ(t.erase(s), TAPE_OK);
    CHECK_EQ(s.bytes.size(), 0);
    CHECK_EQ(t.next(s, rec), TAPE_EOD);
}

TEST(capacity_limits_writes)
{
    MemTapeStream s;
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP, true, 40);
    uint64_t pos;
    CHECK(writeRecord(t, s, 20, 1)); // 28 bytes
    CHECK(t.fits(t.footprint(0)));
    CHECK_EQ(t.beginRecord(s, 5, &pos), TAPE_FULL); // 14 bytes would end at 42
    CHECK_EQ(s.bytes.size(), 28);
    CHECK(writeRecord(t, s, 4, 2)); // ends at 40
    CHECK(t.atCapacity());
    CHECK_EQ(t.writeFilemark(s), TAPE_FULL);
    CHECK_EQ(s.bytes.size(), 40);
}

TEST(record_length_limits)
{
    MemTapeStream s;
    uint64_t pos;
    TapeRecordImage tpc = makeTape(TAPE_FORMAT_TPC);
    CHECK_EQ(tpc.maxRecordLength(), 0xFFFE);
    CHECK_EQ(tpc.beginRecord(s, 0xFFFF, &pos), TAPE_TOO_LONG);
    CHECK_EQ(tpc.beginRecord(s, 0, &pos), TAPE_TOO_LONG);
    TapeRecordImage tap = makeTape(TAPE_FORMAT_TAP);
    CHECK_EQ(tap.maxRecordLength(), 0xFFFFFF);
    CHECK_EQ(s.bytes.size(), 0);
}

TEST(space_records_stops_at_filemarks)
{
    std::vector<uint8_t> img;
    for (int i = 0; i < 3; i++) tapRecord(img, 10, i);
    tapFilemark(img);
    for (int i = 0; i < 3; i++) tapRecord(img, 10, i);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    uint32_t residual;

    CHECK_EQ(t.spaceRecords(s, 5, &residual), TAPE_FILEMARK);
    CHECK_EQ(residual, 2);
    CHECK_EQ(t.blockNumber(), 4); // behind the filemark

    CHECK_EQ(t.spaceRecords(s, 2, &residual), TAPE_OK);
    CHECK_EQ(t.spaceRecords(s, 3, &residual), TAPE_EOD);
    CHECK_EQ(residual, 2);
    CHECK_EQ(t.blockNumber(), 7);

    CHECK_EQ(t.spaceRecords(s, -5, &residual), TAPE_FILEMARK);
    CHECK_EQ(residual, 2);
    CHECK_EQ(t.blockNumber(), 3); // in front of the filemark

    CHECK_EQ(t.spaceRecords(s, -5, &residual), TAPE_BOT);
    CHECK_EQ(residual, 2);
    CHECK(t.atBOT());
}

TEST(space_filemarks)
{
    std::vector<uint8_t> img;
    tapRecord(img, 10, 1);
    tapFilemark(img);
    tapRecord(img, 10, 2);
    tapFilemark(img);
    tapRecord(img, 10, 3);
    MemTapeStream s(img);
    TapeRecordImage t = makeTape(TAPE_FORMAT_TAP);
    uint32_t residual;

    CHECK_EQ(t.spaceFilemarks(s, 2, &residual), TAPE_OK);
    CHECK_EQ(t.blockNumber(), 4);
    CHECK_EQ(t.spaceFilemarks(s, 1, &residual), TAPE_EOD);
    CHECK_EQ(residual, 1);
    CHECK_EQ(t.blockNumber(), 5);

    CHECK_EQ(t.spaceFilemarks(s, -1, &residual), TAPE_OK);
    CHECK_EQ(t.blockNumber(), 3); // in front of the second filemark
    CHECK_EQ(t.spaceFilemarks(s, -2, &residual), TAPE_BOT);
    CHECK_EQ(residual, 1);
    CHECK(t.atBOT());
}

TEST(detect_tap_by_content)
{
    std::vector<uint8_t> img;
    tapRecord(img, 80, 1);
    tapRecord(img, 81, 2);
    tapFilemark(img);
    MemTapeStream s(img);
    bool pad = false;
    CHECK_EQ(TapeRecordImage::detect(s, "backup.img", &pad), TAPE_FORMAT_TAP);
    CHECK(pad);

    std::vector<uint8_t> e11;
    tapRecord(e11, 81, 1, false);
    tapRecord(e11, 80, 2, false);
    MemTapeStream s2(e11);
    CHECK_EQ(TapeRecordImage::detect(s2, "tape.tap", &pad), TAPE_FORMAT_TAP);
    CHECK(!pad);

    // A tape holding only two filemarks
    std::vector<uint8_t> marks;
    tapFilemark(marks);
    tapFilemark(marks);
    MemTapeStream s3(marks);
    CHECK_EQ(TapeRecordImage::detect(s3, "empty.tap", &pad), TAPE_FORMAT_TAP);
}

TEST(detect_raw_images)
{
    bool pad;
    std::vector<uint8_t> zeros(4096, 0);
    MemTapeStream s(zeros);
    CHECK_EQ(TapeRecordImage::detect(s, "tape_001.tap", &pad), TAPE_FORMAT_RAW);

    std::vector<uint8_t> noise(65536);
    uint32_t x = 12345;
    for (auto &b : noise) { x = x * 1103515245 + 12345; b = x >> 16; }
    MemTapeStream s2(noise);
    CHECK_EQ(TapeRecordImage::detect(s2, "tape.tap", &pad), TAPE_FORMAT_RAW);
    CHECK_EQ(TapeRecordImage::detect(s2, "tape.tpc", &pad), TAPE_FORMAT_RAW);

    // ASCII text, such as an ANSI label in a raw image
    std::vector<uint8_t> text(512, ' ');
    memcpy(text.data(), "VOL1BACKUP", 10);
    MemTapeStream s3(text);
    CHECK_EQ(TapeRecordImage::detect(s3, "tape.tap", &pad), TAPE_FORMAT_RAW);
}

TEST(detect_tpc_by_name)
{
    std::vector<uint8_t> img;
    tpcRecord(img, 80, 1);
    tpcRecord(img, 81, 2);
    tpcFilemark(img);
    tpcRecord(img, 2048, 3);
    MemTapeStream s(img);
    bool pad;
    CHECK_EQ(TapeRecordImage::detect(s, "vms.tpc", &pad), TAPE_FORMAT_TPC);
    CHECK(pad);
    CHECK_EQ(TapeRecordImage::detect(s, "VMS.TPC", &pad), TAPE_FORMAT_TPC);
    CHECK_EQ(TapeRecordImage::detect(s, "vms.img", &pad), TAPE_FORMAT_RAW);
}

TEST(detect_empty_images_by_name)
{
    MemTapeStream s;
    bool pad;
    CHECK_EQ(TapeRecordImage::detect(s, "new.tap", &pad), TAPE_FORMAT_TAP);
    CHECK_EQ(TapeRecordImage::detect(s, "NEW.TAP", &pad), TAPE_FORMAT_TAP);
    CHECK_EQ(TapeRecordImage::detect(s, "new.tpc", &pad), TAPE_FORMAT_TPC);
    CHECK_EQ(TapeRecordImage::detect(s, "tape.000", &pad), TAPE_FORMAT_RAW);
    CHECK_EQ(TapeRecordImage::detect(s, "noext", &pad), TAPE_FORMAT_RAW);
}
