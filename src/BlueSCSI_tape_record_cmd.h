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

#ifndef BLUESCSI_TAPE_RECORD_CMD_H
#define BLUESCSI_TAPE_RECORD_CMD_H

#include "BlueSCSI_tape_records.h"

struct TapeRecordDrive
{
    TapeRecordImage *tape;
    TapeStream *stream;
    bool writable;
    bool variable;         // variable-length blocks; otherwise fixed blocks of block_length
    uint32_t block_length; // fixed block length
};

// Execute the sequential-access command in scsiDev.cdb on a
// record-structured image. Returns 0 when the command is not one of the
// tape commands handled here.
int scsiTapeRecordCommand(TapeRecordDrive &drive);

#endif
