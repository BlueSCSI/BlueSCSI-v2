//	Copyright (C) 2013 Michael McMaster <michael@codesrc.com>
//
//	This file is part of SCSI2SD.
//
//	SCSI2SD is free software: you can redistribute it and/or modify
//	it under the terms of the GNU General Public License as published by
//	the Free Software Foundation, either version 3 of the License, or
//	(at your option) any later version.
//
//	SCSI2SD is distributed in the hope that it will be useful,
//	but WITHOUT ANY WARRANTY; without even the implied warranty of
//	MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
//	GNU General Public License for more details.
//
//	You should have received a copy of the GNU General Public License
//	along with SCSI2SD.  If not, see <http://www.gnu.org/licenses/>.
#ifndef SCSI_H
#define SCSI_H

#include "geometry.h"
#include "sense.h"

#include <stdint.h>

typedef enum
{
	// internal bits
	__scsiphase_msg = 1,
	__scsiphase_cd = 2,
	__scsiphase_io = 4,

	BUS_FREE = -1,
	BUS_BUSY = -2,
	ARBITRATION = -3,
	SELECTION = -4,
	RESELECTION = -5,
	STATUS = __scsiphase_cd | __scsiphase_io,
	COMMAND = __scsiphase_cd,
	DATA_IN = __scsiphase_io,
	DATA_OUT = 0,
	MESSAGE_IN = __scsiphase_msg | __scsiphase_cd | __scsiphase_io,
	MESSAGE_OUT = __scsiphase_msg | __scsiphase_cd
} SCSI_PHASE;

typedef enum
{
	GOOD = 0,
	CHECK_CONDITION = 2,
	BUSY = 0x8,
	INTERMEDIATE = 0x10,
	CONFLICT = 0x18
} SCSI_STATUS;

typedef enum
{
	MSG_COMMAND_COMPLETE = 0,
	MSG_REJECT = 0x7,
	MSG_LINKED_COMMAND_COMPLETE = 0x0A,
	MSG_LINKED_COMMAND_COMPLETE_WITH_FLAG = 0x0B
} SCSI_MESSAGE;

typedef enum
{
	COMPAT_UNKNOWN,
	COMPAT_SCSI1,

	// Messages are being used, yet SCSI 2 mode is disabled.
	// This impacts interpretation of INQUIRY commands.
	COMPAT_SCSI2_DISABLED,

	COMPAT_SCSI2
} SCSI_COMPAT_MODE;

// Maximum value for bytes-per-sector.
#ifndef MAX_SECTOR_SIZE
#define MAX_SECTOR_SIZE 8192
#endif

#ifndef MIN_SECTOR_SIZE
#define MIN_SECTOR_SIZE 64
#endif

#ifndef SCSI2SD_BUFFER_SIZE
#define SCSI2SD_BUFFER_SIZE (MAX_SECTOR_SIZE * 8)
#endif

// Shadow parameters, possibly not saved to flash yet.
// Set via Mode Select
typedef struct
{
	uint16_t bytesPerSector;
	uint8_t tapeDensity;      // Density code from the block descriptor, 0 for the configured default
	uint8_t tapeBufferedMode; // Buffered mode bits (6..4) of the mode parameter header
	uint8_t tapeBlockMode;    // TAPE_BLOCK_MODE_*: block mode the host selected with MODE SELECT
} LiveCfg;

// Tape block mode: the image default until the host selects fixed-length
// blocks or, with a block length of zero, variable-length blocks
#define TAPE_BLOCK_MODE_DEFAULT 0
#define TAPE_BLOCK_MODE_FIXED 1
#define TAPE_BLOCK_MODE_VARIABLE 2

typedef struct
{
	uint8_t targetId;

	const S2S_TargetCfg* cfg;

	LiveCfg liveCfg;

	ScsiSense sense;

	uint16_t unitAttention; // Set to the sense qualifier key to be returned.
	uint8_t unitAttentionStop; // Indicates if unit attention has to be stopped.

	// Only let the reserved initiator talk to us.
	// A 3rd party may be sending the RESERVE/RELEASE commands
	int reservedId; // 0 -> 7 if reserved. -1 if not reserved.
	int reserverId; // 0 -> 7 if reserved. -1 if not reserved.

	uint8_t syncOffset;
	uint8_t syncPeriod;

	uint8_t started; // Controlled by START STOP UNIT

	uint8_t busWidth; // 0: 8-bit, 1: 16-bit, 2: 32-bit
	uint8_t tapeMarkCount; // Number of times tape mark has been reached
} TargetState;

typedef struct
{
	// TODO reduce this buffer size and add a proper cache
	// Must be aligned for DMA
	// 65536 bytes is the DMA limit
	uint8_t data[SCSI2SD_BUFFER_SIZE];

	TargetState targets[S2S_MAX_TARGETS];
	TargetState* target;
	S2S_BoardCfg boardCfg;


	// Set to true (1) if the ATN flag was set, and we need to
	// enter the MESSAGE_OUT phase.
	int atnFlag;

	// Set to true (1) if the RST flag was set.
	volatile int resetFlag;

	// Set to sel register if the SEL flag was set.
	volatile int selFlag;

	// Set to true (1) if a parity error was observed.
	int parityError;

	int phase;

	int dataPtr; // Index into data, reset on [re]selection to savedDataPtr
	int savedDataPtr; // Index into data, initially 0.
	int dataLen;

	uint8_t cdb[20]; // command descriptor block
	uint8_t cdbLen; // 6, 10, or 12 byte message.
	int8_t lun; // Target lun, set by IDENTIFY message.
	uint8_t discPriv; // Disconnect priviledge.
	uint8_t compatMode; // SCSI_COMPAT_MODE

	// Only let the reserved initiator talk to us.
	// A 3rd party may be sending the RESERVE/RELEASE commands
	int initiatorId; // 0 -> 7. Set during the selection phase.

	// SCSI_STATUS value.
	// Change to CHECK_CONDITION when setting a SENSE value
	uint8_t status;

	uint8_t msgIn;
	uint8_t msgOut;

	void (*postDataOutHook)(void);

	uint8_t cmdCount;
	uint8_t selCount;
	uint8_t rstCount;
	uint8_t msgCount;
	uint8_t watchdogTick;
	uint8_t lastStatus;
	uint8_t lastSense;
	uint16_t lastSenseASC;
	uint8_t minSyncPeriod; // Debug use only.

	int needSyncNegotiationAck;
	int sdUnderrunCount;

	// Estimate of the SCSI host actual speed
	uint32_t hostSpeedKBs;
	int hostSpeedMeasured;
} ScsiDevice;

typedef enum
{
	VENDOR_EXTENSION_OPTICAL_PLEXTOR = 1 << 0,
} VENDOR_EXTENSION_OPTICAL;


extern ScsiDevice scsiDev;

// Bus free delay override (microseconds). 0 = use compatMode default.
extern uint8_t g_scsi_busFreeDelayUs;

void process_Status(void);
int process_MessageIn(int releaseBusFree);
void enter_BusFree(void);

void scsiInit(void);
void scsiPoll(void);
void scsiDisconnect(void);
int scsiReconnect(void);

// REQUEST SENSE command handler - formats sense data based on quirks
// Supports XEBEC (4-byte), OMTI (4/12-byte), and standard SCSI-1/2 formats
void s2s_scsiRequestSense(void);

// RESERVE/RELEASE command handler (0x16/0x17)
// Handles extent reservation, third-party reservation, and CONFLICT status
void s2s_doReserveRelease(void);


// Utility macros, consistent with the Linux Kernel code.
#define likely(x)       __builtin_expect(!!(x), 1)
#define unlikely(x)     __builtin_expect(!!(x), 0)
//#define likely(x)       (x)
//#define unlikely(x)     (x)

// Unit test support - expose internal functions when UNIT_TEST is defined
// These functions are normally static in scsi.c but need external linkage for testing
#ifdef UNIT_TEST
void enter_MessageIn(uint8_t message);
void enter_Status(uint8_t status);
void enter_DataIn(int len);
#endif

#endif
