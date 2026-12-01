/* Record-structured tape image formats
 *
 * Copyright (c) 2026 Hans Hübner
 *
 * This file is licensed under the GPL version 3 or any later version.
 *
 * https://www.gnu.org/licenses/gpl-3.0.html
 * ----
 * This program is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program.  If not, see <https://www.gnu.org/licenses/>.
 */

/* A record-structured tape image holds a whole tape in one file: data
 * records of individual lengths, filemarks between them, and end of data at
 * the end of the file. Two formats are supported:
 *
 * - SIMH TAP: a record is a 32-bit little-endian length, the data padded to
 *   an even length, and the length again. A length of zero is a filemark,
 *   0xFFFFFFFF marks end of medium and 0xFFFEFFFF is an erase gap. The top
 *   four bits of a length are its class: class 0 is a good record, class 8
 *   a record recorded with an error.
 * - TPC: a record is a 16-bit little-endian length followed by the data
 *   padded to an even length. A length of zero is a filemark and 0xFFFF
 *   marks end of medium.
 *
 * Both formats also exist without the padding byte; detection finds out
 * which variant an image uses.
 *
 * TapeRecordImage keeps the head position and implements reading, writing
 * and positioning on top of a TapeStream, so that it runs both on the SD
 * card and against a memory buffer in the host-side tests. A TPC record
 * carries no trailing length, so moving backwards over one looks up where
 * it begins in a cache of recently passed objects, or scans forward from the
 * closest checkpoint in front of the head. Checkpoints are collected while
 * the head moves forward; LOCATE starts from them, too.
 */

#ifndef BLUESCSI_TAPE_RECORDS_H
#define BLUESCSI_TAPE_RECORDS_H

#include <stdint.h>
#include <stddef.h>

enum TapeImageFormat : uint8_t
{
    TAPE_FORMAT_RAW = 0, // fixed-size blocks, filemarks as image file boundaries
    TAPE_FORMAT_TAP,     // SIMH TAP
    TAPE_FORMAT_TPC,     // TPC
};

// Byte-addressed access to the image file. Reads and writes transfer the
// whole range or fail.
class TapeStream
{
public:
    virtual ~TapeStream() {}
    virtual uint64_t size() = 0;
    virtual bool read(uint64_t pos, void *buf, size_t len) = 0;
    virtual bool write(uint64_t pos, const void *buf, size_t len) = 0;
    virtual bool truncate(uint64_t len) = 0;
    // Make the data written so far, and the image length, durable
    virtual void flush() {}
};

enum TapeStatus : uint8_t
{
    TAPE_OK,           // moved over a data record, or the operation completed
    TAPE_FILEMARK,     // moved over a filemark
    TAPE_EOD,          // end of data at the head; the head did not move
    TAPE_BOT,          // beginning of tape; the head did not move
    TAPE_FULL,         // the write would exceed the tape capacity; nothing written
    TAPE_TOO_LONG,     // the record length does not fit the image format
    TAPE_MEDIUM_ERROR, // the image structure is damaged at the head
    TAPE_IO_ERROR,     // the image file could not be read or written
};

struct TapeRecord
{
    uint32_t length;   // data bytes
    uint64_t data_pos; // offset of the data in the image file
    bool bad;          // recorded with an error (SIMH TAP class 8)
};

#define TAPE_RECORD_CHECKPOINTS 16

class TapeRecordImage
{
public:
    // Set up an image of the given format with the head at beginning of
    // tape. A capacity of 0 means unlimited.
    void init(TapeImageFormat format, bool pad, uint64_t capacity_bytes);

    // Format of the image: TAP when its first records are consistent SIMH
    // TAP records, TPC when it is named *.tpc and its first records are
    // consistent TPC records, raw otherwise. An empty image takes its format
    // from its extension, .tap or .tpc. Sets *pad to the padding variant.
    static TapeImageFormat detect(TapeStream &s, const char *filename, bool *pad);

    TapeImageFormat format() const { return m_format; }
    bool padded() const { return m_pad; }

    void rewind();
    uint64_t headPosition() const { return m_head; }
    // Number of records and filemarks between beginning of tape and the head
    uint32_t blockNumber() const { return m_block; }
    bool atBOT() const { return m_head == 0; }
    // True when the head is at or behind the capacity limit
    bool atCapacity() const { return m_capacity != 0 && m_head >= m_capacity; }
    // Longest record the format can hold, limited to what a SCSI command can transfer
    uint32_t maxRecordLength() const;

    void setCapacity(uint64_t capacity_bytes) { m_capacity = capacity_bytes; }
    // Image bytes a record of `len` data bytes occupies; a filemark for 0
    uint64_t footprint(uint32_t len) const { return len ? headerSize() + paddedLength(len) + trailerSize() : headerSize(); }
    // True when `bytes` more image bytes at the head stay within the capacity
    bool fits(uint64_t bytes) const { return m_capacity == 0 || m_head + bytes <= m_capacity; }

    // Move over the object behind the head: a data record (TAPE_OK, with
    // `rec` describing it), a filemark (TAPE_FILEMARK), or report end of
    // data (TAPE_EOD) without moving.
    TapeStatus next(TapeStream &s, TapeRecord &rec);

    // Move backwards over the object in front of the head, leaving the head
    // on its beginning-of-tape side. TAPE_BOT when the head is at the
    // beginning of tape.
    TapeStatus previous(TapeStream &s, TapeRecord &rec);

    // Write a data record of `len` bytes at the head, cutting off everything
    // behind it. beginRecord writes the record framing in front of the data
    // and returns where the caller writes the data; endRecord completes the
    // record and moves the head behind it.
    TapeStatus beginRecord(TapeStream &s, uint32_t len, uint64_t *data_pos);
    TapeStatus endRecord(TapeStream &s, uint32_t len);

    // Write a filemark at the head, cutting off everything behind it
    TapeStatus writeFilemark(TapeStream &s);

    // Cut off everything behind the head
    TapeStatus erase(TapeStream &s);

    // SPACE over `count` records, negative towards beginning of tape. A
    // filemark stops the motion: forward behind the filemark, backward in
    // front of it. *residual holds the count of records not spaced over.
    TapeStatus spaceRecords(TapeStream &s, int32_t count, uint32_t *residual);

    // SPACE over `count` filemarks, negative towards beginning of tape.
    // Backwards the head ends in front of the last filemark passed.
    TapeStatus spaceFilemarks(TapeStream &s, int32_t count, uint32_t *residual);

    // Move the head to end of data
    TapeStatus spaceToEOD(TapeStream &s);

    // Move the head in front of the object with the given block number
    TapeStatus locate(TapeStream &s, uint32_t block);

private:
    struct Checkpoint
    {
        uint64_t pos;
        uint32_t block;
    };

    TapeImageFormat m_format;
    bool m_pad;
    uint64_t m_capacity;
    uint64_t m_head;
    uint32_t m_block;

    Checkpoint m_checkpoints[TAPE_RECORD_CHECKPOINTS];
    uint16_t m_checkpoint_count;
    uint32_t m_checkpoint_interval;
    uint32_t m_generation;

    uint64_t paddedLength(uint32_t len) const { return m_pad ? ((uint64_t)len + 1) & ~(uint64_t)1 : len; }
    uint32_t headerSize() const { return m_format == TAPE_FORMAT_TPC ? 2 : 4; }
    uint32_t trailerSize() const { return m_format == TAPE_FORMAT_TPC ? 0 : 4; }

    // Parse the object starting at `pos`. On TAPE_OK and TAPE_FILEMARK,
    // *start is where the object begins after any erase gaps and *end is
    // where the following object begins.
    TapeStatus parseForward(TapeStream &s, uint64_t pos, TapeRecord &rec, uint64_t *start, uint64_t *end);

    // Parse the object ending at `pos`; *start receives where it begins
    TapeStatus parseBackward(TapeStream &s, uint64_t pos, TapeRecord &rec, uint64_t *start);

    void noteBoundary();
    void cacheBoundary(uint64_t pos, uint32_t block);
    bool cachedBoundary(uint32_t block, uint64_t *pos) const;
    void newGeneration();
    TapeStatus cutAtHead(TapeStream &s, uint64_t needed);
};

#endif
