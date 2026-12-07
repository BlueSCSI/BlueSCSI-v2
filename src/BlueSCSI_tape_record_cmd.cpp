/* SCSI tape commands on record-structured tape images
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

/* A record-structured image keeps the length of every record, so the drive
 * transfers variable-length blocks the way a real tape does: a READ returns
 * one record, a WRITE writes one record of the transfer length. In fixed
 * block mode every record is one block of the selected block length.
 *
 * Sense data follows SCSI-2 chapter 10: the information field holds the
 * residue of a READ, WRITE, VERIFY or SPACE, negative for an overlength
 * record and for spacing towards beginning of tape.
 */

#include "BlueSCSI_tape_record_cmd.h"
#include "BlueSCSI_log.h"
#include <scsiPhy.h>
#include <string.h>

#include <scsi2sd.h>
extern "C" {
#include <scsi.h>
}

static void clearTapeSense()
{
    scsiDev.target->sense.filemark = false;
    scsiDev.target->sense.eom = false;
    scsiDev.target->sense.ili = false;
    scsiDev.target->sense.info = 0;
}

static void finish(uint8_t key, uint16_t asc)
{
    scsiDev.status = (key == NO_SENSE && asc == NO_ADDITIONAL_SENSE_INFORMATION
                      && !scsiDev.target->sense.filemark && !scsiDev.target->sense.eom
                      && !scsiDev.target->sense.ili) ? GOOD : CHECK_CONDITION;
    scsiDev.target->sense.code = key;
    scsiDev.target->sense.asc = asc;
    scsiDev.phase = STATUS;
}

static void good()
{
    finish(NO_SENSE, NO_ADDITIONAL_SENSE_INFORMATION);
}

// The tape the current command runs on, for log messages
static TapeRecordImage *g_current_tape;

// Report a failed motion or transfer. `residue` goes to the information field.
static void failWith(TapeStatus st, int32_t residue)
{
    uint32_t block = g_current_tape->blockNumber();
    scsiDev.target->sense.info = (uint32_t)residue;
    switch (st)
    {
        case TAPE_FILEMARK:
            scsiDev.target->sense.filemark = true;
            finish(NO_SENSE, FILEMARK_DETECTED);
            break;
        case TAPE_EOD:
            finish(BLANK_CHECK, END_OF_DATA_DETECTED);
            break;
        case TAPE_BOT:
            scsiDev.target->sense.eom = true;
            finish(NO_SENSE, BEGINNING_OF_PARTITION_MEDIUM_DETECTED);
            break;
        case TAPE_FULL:
            scsiDev.target->sense.eom = true;
            finish(VOLUME_OVERFLOW, END_OF_PARTITION_MEDIUM_DETECTED);
            break;
        case TAPE_TOO_LONG:
            finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            break;
        case TAPE_MEDIUM_ERROR:
            logmsg("Tape image of SCSI ID ", (int)scsiDev.target->targetId, " is damaged behind block ", (int)block);
            finish(MEDIUM_ERROR, UNRECOVERED_READ_ERROR);
            break;
        case TAPE_IO_ERROR:
        default:
            logmsg("Tape image access failed for SCSI ID ", (int)scsiDev.target->targetId, " at block ", (int)block);
            finish(MEDIUM_ERROR, UNRECOVERED_READ_ERROR);
            break;
    }
}

static void sendData(const uint8_t *buf, uint32_t len)
{
    if (len == 0) return;
    scsiEnterPhase(DATA_IN);
    scsiWrite(buf, len);
}

// Receive data from the host; false on a parity error
static bool receiveData(uint8_t *buf, uint32_t len)
{
    scsiEnterPhase(DATA_OUT);
    int parityError = 0;
    scsiRead(buf, len, &parityError);
    return !(parityError && (scsiDev.boardCfg.flags & S2S_CFG_ENABLE_PARITY));
}

static uint32_t transferLength(int offset)
{
    return ((uint32_t)scsiDev.cdb[offset] << 16) | ((uint32_t)scsiDev.cdb[offset + 1] << 8) | scsiDev.cdb[offset + 2];
}

static bool checkWritable(TapeRecordDrive &drive)
{
    if (!drive.writable)
    {
        logmsg("WARNING: Host attempted write to read-only tape ID ", (int)scsiDev.target->targetId);
        finish(DATA_PROTECT, WRITE_PROTECTED);
        return false;
    }
    return true;
}

// The FIXED bit must match the block mode the host selected
static bool checkFixedBit(TapeRecordDrive &drive, bool fixed)
{
    if (fixed && drive.variable)
    {
        dbgmsg("------ Fixed-block transfer requested in variable block mode");
        finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
        return false;
    }
    return true;
}

// Transfer the first `len` bytes of a record to the host
static TapeStatus sendRecord(TapeRecordDrive &drive, const TapeRecord &rec, uint32_t len)
{
    uint32_t done = 0;
    while (done < len)
    {
        uint32_t chunk = len - done;
        if (chunk > sizeof(scsiDev.data)) chunk = sizeof(scsiDev.data);
        if (!drive.stream->read(rec.data_pos + done, scsiDev.data, chunk))
        {
            return TAPE_IO_ERROR;
        }
        sendData(scsiDev.data, chunk);
        done += chunk;
    }
    return TAPE_OK;
}

static void readVariable(TapeRecordDrive &drive, uint32_t length, bool sili)
{
    TapeRecord rec;
    TapeStatus st = drive.tape->next(*drive.stream, rec);
    if (st != TAPE_OK)
    {
        failWith(st, length);
        return;
    }

    uint32_t len = rec.length < length ? rec.length : length;
    dbgmsg("------ Read tape record of ", (int)rec.length, " bytes, ", (int)length, " requested, at block ",
           (int)(drive.tape->blockNumber() - 1));
    st = sendRecord(drive, rec, len);
    if (st != TAPE_OK)
    {
        failWith(st, length - len);
        return;
    }
    if (rec.bad)
    {
        scsiDev.target->sense.info = length - len;
        finish(MEDIUM_ERROR, UNRECOVERED_READ_ERROR);
    }
    else if (rec.length != length && !sili)
    {
        // SCSI-2 10.2.4: the information field holds the requested length
        // minus the actual record length.
        scsiDev.target->sense.ili = true;
        scsiDev.target->sense.info = (uint32_t)((int32_t)length - (int32_t)rec.length);
        finish(NO_SENSE, NO_ADDITIONAL_SENSE_INFORMATION);
    }
    else
    {
        good();
    }
}

static void readFixed(TapeRecordDrive &drive, uint32_t blocks)
{
    uint32_t block_length = drive.block_length;
    uint32_t fill = 0;
    for (uint32_t i = 0; i < blocks; i++)
    {
        TapeRecord rec;
        TapeStatus st = drive.tape->next(*drive.stream, rec);
        if (st == TAPE_OK && rec.length == block_length && !rec.bad)
        {
            if (fill + block_length > sizeof(scsiDev.data))
            {
                sendData(scsiDev.data, fill);
                fill = 0;
            }
            if (!drive.stream->read(rec.data_pos, scsiDev.data + fill, block_length))
            {
                sendData(scsiDev.data, fill);
                failWith(TAPE_IO_ERROR, blocks - i);
                return;
            }
            fill += block_length;
            continue;
        }

        sendData(scsiDev.data, fill);
        if (st != TAPE_OK)
        {
            failWith(st, blocks - i);
        }
        else if (rec.bad)
        {
            scsiDev.target->sense.info = blocks - i;
            finish(MEDIUM_ERROR, UNRECOVERED_READ_ERROR);
        }
        else
        {
            // SCSI-2 10.2.4: the information field holds the requested
            // block count minus the blocks read before the incorrect one.
            dbgmsg("------ Tape record of ", (int)rec.length, " bytes in fixed block mode of ", (int)block_length);
            scsiDev.target->sense.ili = true;
            scsiDev.target->sense.info = blocks - i;
            finish(NO_SENSE, NO_ADDITIONAL_SENSE_INFORMATION);
        }
        return;
    }
    sendData(scsiDev.data, fill);
    good();
}

static void writeVariable(TapeRecordDrive &drive, uint32_t length)
{
    uint64_t data_pos;
    TapeStatus st = drive.tape->beginRecord(*drive.stream, length, &data_pos);
    if (st != TAPE_OK)
    {
        if (st == TAPE_TOO_LONG)
        {
            dbgmsg("------ Tape record of ", (int)length, " bytes exceeds the image format limit of ",
                   (int)drive.tape->maxRecordLength());
        }
        failWith(st, length);
        return;
    }

    uint32_t done = 0;
    while (done < length)
    {
        uint32_t chunk = length - done;
        if (chunk > sizeof(scsiDev.data)) chunk = sizeof(scsiDev.data);
        if (!receiveData(scsiDev.data, chunk))
        {
            drive.tape->erase(*drive.stream);
            finish(ABORTED_COMMAND, SCSI_PARITY_ERROR);
            return;
        }
        if (!drive.stream->write(data_pos + done, scsiDev.data, chunk))
        {
            drive.tape->erase(*drive.stream);
            scsiDev.target->sense.info = length;
            finish(MEDIUM_ERROR, WRITE_ERROR);
            return;
        }
        done += chunk;
    }

    st = drive.tape->endRecord(*drive.stream, length);
    if (st != TAPE_OK)
    {
        drive.tape->erase(*drive.stream);
        scsiDev.target->sense.info = length;
        finish(MEDIUM_ERROR, WRITE_ERROR);
        return;
    }
    dbgmsg("------ Wrote tape record of ", (int)length, " bytes, now at block ", (int)drive.tape->blockNumber());
    good();
}

static void writeFixed(TapeRecordDrive &drive, uint32_t blocks)
{
    uint32_t block_length = drive.block_length;
    if (!drive.tape->fits(drive.tape->footprint(block_length) * blocks))
    {
        // SCSI-2 10.2.14: nothing is written past the end of the medium.
        failWith(TAPE_FULL, blocks);
        return;
    }

    uint32_t per_chunk = sizeof(scsiDev.data) / block_length;
    uint32_t done = 0;
    while (done < blocks)
    {
        uint32_t chunk = blocks - done;
        if (chunk > per_chunk) chunk = per_chunk;
        if (!receiveData(scsiDev.data, chunk * block_length))
        {
            finish(ABORTED_COMMAND, SCSI_PARITY_ERROR);
            return;
        }
        for (uint32_t i = 0; i < chunk; i++)
        {
            uint64_t data_pos;
            TapeStatus st = drive.tape->beginRecord(*drive.stream, block_length, &data_pos);
            if (st == TAPE_OK
                && !drive.stream->write(data_pos, scsiDev.data + i * block_length, block_length))
            {
                st = TAPE_IO_ERROR;
            }
            if (st == TAPE_OK)
            {
                st = drive.tape->endRecord(*drive.stream, block_length);
            }
            if (st != TAPE_OK)
            {
                drive.tape->erase(*drive.stream);
                scsiDev.target->sense.info = blocks - done - i;
                finish(MEDIUM_ERROR, WRITE_ERROR);
                return;
            }
        }
        done += chunk;
    }
    good();
}

static void writeFilemarks(TapeRecordDrive &drive, uint32_t count)
{
    if (count == 0)
    {
        // Only buffered data has to reach the medium, which the caller's
        // flush does.
        good();
        return;
    }
    if (!drive.tape->fits(drive.tape->footprint(0) * count))
    {
        failWith(TAPE_FULL, count);
        return;
    }
    for (uint32_t i = 0; i < count; i++)
    {
        TapeStatus st = drive.tape->writeFilemark(*drive.stream);
        if (st != TAPE_OK)
        {
            scsiDev.target->sense.info = count - i;
            finish(MEDIUM_ERROR, WRITE_ERROR);
            return;
        }
    }
    dbgmsg("------ Wrote ", (int)count, " filemark(s), now at block ", (int)drive.tape->blockNumber());
    good();
}

static void space(TapeRecordDrive &drive, uint8_t code, int32_t count)
{
    uint32_t residual = 0;
    TapeStatus st;
    switch (code)
    {
        case 0: st = drive.tape->spaceRecords(*drive.stream, count, &residual); break;
        case 1: st = drive.tape->spaceFilemarks(*drive.stream, count, &residual); break;
        case 3: st = drive.tape->spaceToEOD(*drive.stream); break;
        default:
            dbgmsg("------ SPACE code ", (int)code, " is not supported");
            finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            return;
    }
    dbgmsg("------ Space code ", (int)code, " count ", (int)count, " now at block ", (int)drive.tape->blockNumber());
    if (st == TAPE_OK)
    {
        good();
    }
    else
    {
        failWith(st, count < 0 ? -(int32_t)residual : (int32_t)residual);
    }
}

static void readBlockLimits(TapeRecordDrive &drive)
{
    uint32_t max_length = drive.tape->maxRecordLength();
    scsiDev.data[0] = 0; // Granularity
    scsiDev.data[1] = max_length >> 16;
    scsiDev.data[2] = max_length >> 8;
    scsiDev.data[3] = max_length;
    scsiDev.data[4] = 0; // Minimum block length
    scsiDev.data[5] = 1;
    scsiDev.dataLen = 6;
    scsiDev.phase = DATA_IN;
}

static void readPosition(TapeRecordDrive &drive)
{
    uint32_t block = drive.tape->blockNumber();
    memset(scsiDev.data, 0, 20);
    if (block == 0) scsiDev.data[0] |= 0x80; // Beginning of partition
    if (drive.tape->atCapacity()) scsiDev.data[0] |= 0x40; // End of partition
    for (int i = 0; i < 2; i++)
    {
        // First block location and last block location
        scsiDev.data[4 + 4 * i] = block >> 24;
        scsiDev.data[5 + 4 * i] = block >> 16;
        scsiDev.data[6 + 4 * i] = block >> 8;
        scsiDev.data[7 + 4 * i] = block;
    }
    scsiDev.dataLen = 20;
    scsiDev.phase = DATA_IN;
}

int scsiTapeRecordCommand(TapeRecordDrive &drive)
{
    g_current_tape = drive.tape;
    uint8_t command = scsiDev.cdb[0];
    switch (command)
    {
        case 0x08: // READ(6)
        {
            bool fixed = scsiDev.cdb[1] & 1;
            bool sili = scsiDev.cdb[1] & 2;
            uint32_t length = transferLength(2);
            clearTapeSense();
            if (!checkFixedBit(drive, fixed)) break;
            if (fixed && sili)
            {
                // SCSI-2 10.2.4: SILI and FIXED together are an error.
                finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
            }
            else if (length == 0)
            {
                good();
            }
            else if (fixed)
            {
                readFixed(drive, length);
            }
            else
            {
                readVariable(drive, length, sili);
            }
            break;
        }

        case 0x0A: // WRITE(6)
        {
            bool fixed = scsiDev.cdb[1] & 1;
            uint32_t length = transferLength(2);
            clearTapeSense();
            if (!checkFixedBit(drive, fixed) || !checkWritable(drive)) break;
            if (length == 0)
            {
                good();
            }
            else if (fixed)
            {
                writeFixed(drive, length);
            }
            else
            {
                writeVariable(drive, length);
            }
            drive.stream->flush();
            break;
        }

        case 0x10: // WRITE FILEMARKS
        {
            clearTapeSense();
            if (scsiDev.cdb[1] & 2)
            {
                dbgmsg("------ Setmarks are not supported");
                finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                break;
            }
            if (!checkWritable(drive)) break;
            writeFilemarks(drive, transferLength(2));
            drive.stream->flush();
            break;
        }

        case 0x11: // SPACE
        {
            // SCSI-2 10.2.12: the count is a 24-bit two's complement value.
            uint32_t raw = transferLength(2);
            int32_t count = (raw & 0x800000) ? (int32_t)(raw | 0xFF000000) : (int32_t)raw;
            clearTapeSense();
            space(drive, scsiDev.cdb[1] & 7, count);
            break;
        }

        case 0x13: // VERIFY: the image holds no check data, so verifying spaces over the blocks.
        {
            bool fixed = scsiDev.cdb[1] & 1;
            clearTapeSense();
            if (scsiDev.cdb[1] & 2)
            {
                dbgmsg("------ Verify with byte compare is not implemented");
                finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                break;
            }
            if (!checkFixedBit(drive, fixed)) break;
            uint32_t length = transferLength(2);
            if (length == 0)
            {
                good();
                break;
            }
            int32_t blocks = fixed ? (int32_t)length : 1;
            uint32_t residual;
            TapeStatus st = drive.tape->spaceRecords(*drive.stream, blocks, &residual);
            if (st == TAPE_OK) good();
            else failWith(st, fixed ? residual : length);
            break;
        }

        case 0x19: // ERASE: everything from the head to the end of the tape is gone.
        {
            clearTapeSense();
            if (!checkWritable(drive)) break;
            TapeStatus st = drive.tape->erase(*drive.stream);
            drive.stream->flush();
            if (st == TAPE_OK) good();
            else finish(MEDIUM_ERROR, WRITE_ERROR);
            break;
        }

        case 0x01: // REWIND
            clearTapeSense();
            drive.tape->rewind();
            good();
            break;

        case 0x05: // READ BLOCK LIMITS
            readBlockLimits(drive);
            break;

        case 0x2B: // LOCATE
        {
            clearTapeSense();
            if ((scsiDev.cdb[1] & 2) && scsiDev.cdb[8] != 0)
            {
                dbgmsg("------ LOCATE to partition ", (int)scsiDev.cdb[8], " is not supported");
                finish(ILLEGAL_REQUEST, INVALID_FIELD_IN_CDB);
                break;
            }
            uint32_t block = ((uint32_t)scsiDev.cdb[3] << 24) | ((uint32_t)scsiDev.cdb[4] << 16)
                | ((uint32_t)scsiDev.cdb[5] << 8) | scsiDev.cdb[6];
            TapeStatus st = drive.tape->locate(*drive.stream, block);
            dbgmsg("------ Locate to block ", (int)block, " now at block ", (int)drive.tape->blockNumber());
            if (st == TAPE_OK) good();
            else failWith(st, 0);
            break;
        }

        case 0x34: // READ POSITION
            readPosition(drive);
            break;

        case 0x18: // COPY
        case 0x3A: // COPY AND VERIFY
            logmsg("COPY is supported on raw tape images only");
            clearTapeSense();
            finish(ILLEGAL_REQUEST, INVALID_COMMAND_OPERATION_CODE);
            break;

        default:
            return 0;
    }
    return 1;
}
