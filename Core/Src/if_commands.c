/*
 * if_commands.c
 *
 *  Created on: Nov 15, 2024
 *      Author: GeorgeVigelette
 */

#include "main.h"
#include "if_commands.h"
#include "common.h"
#include "module_manager.h"
#include "uart_comms.h"
#include "i2c_master.h"
#include "i2c_slave.h"
#include "i2c_protocol.h"
#include "trigger.h"
#include "tx7332.h"
#include "demo.h"
#include "thermistor.h"
#include "lifu_config.h"
#include "presets.h"
#include "preset_policy.h"
#include "thermal_limits.h"

#include <stdio.h>
#include <stdbool.h>
#include <string.h>

#define COMMS_TIMEOUT 250

extern bool _enter_dfu;
// A module bootloader's I2C address before the master enumerates it
// (openlifu_sdk.io.LIFUDFU).
#define MODULE_BL_DEFAULT_I2C_ADDR 0x72U

extern TX7332 transmitters[2];
extern bool async_enabled;

static uint32_t id_words[3] = {0};
static uint8_t sigchk_reply[1U + SIGCHK_HEADER_LEN];   // OW_CMD_SIGCHK
static uint8_t bl_version[BL_VERSION_MAX_LEN];         // OW_CMD_BL_VERSION
static char retTriggerJson[0xFF];
static uint8_t module_count = 0;
static uint8_t node_mode_byte = NODE_MODE_APP;   // this node runs application firmware
static uint8_t module_mode_byte = 0;             // scratch for OW_CTRL_GET_MODULE_MODE reply

uint8_t send_buff[I2C_BUFFER_SIZE] = {0};
uint8_t receive_buffer[I2C_BUFFER_SIZE] = {0};

#define ARRAY_SIZE(arr) (sizeof(arr) / sizeof((arr)[0]))



// OW_CTRL_SET_PROFILE_CYCLE payload: [profile_count:1][n_chips:1][exec_order_len:1]
// header, then the execution order bytes, then one little-endian uint32
// apodization register per chip per profile.
#define PROFILE_CYCLE_HEADER_LEN 3

// Per-chip record of which delay/pattern profiles have been written, plus
// their popcounts. Doubles as the OW_TX7332_STATUS response payload, so the
// field order (counts first, then masks) is the wire format.
typedef struct {
	uint8_t delay_profile_count;
	uint8_t pattern_profile_count;
	uint16_t delay_profiles_mask;
	uint32_t pattern_profiles_mask;
} TxProfileCache;

// Stores execution_order and apodization data for multi-profile auto-cycling.
typedef struct {
	uint8_t profile_count;                 
	uint8_t exec_order_len;                
	uint8_t execution_order[MAX_EXECUTION_ORDER];
	uint8_t current_exec_index;             
	bool is_configured;                     
} ProfileCycleConfig;

static ProfileCycleConfig profile_cycle = {0};

static TxProfileCache tx_profile_cache[TX_PER_MODULE] = {0};
static uint8_t selected_profile_response = 0;

// Profiles are 1-based in the host API and mapped to 0-based selector fields on-chip.
static bool IsValidProfile(uint8_t profile)
{
	return (profile >= 1U) && (profile <= MAX_PROFILES);
}

static void cache_profiles_from_register_range(uint8_t tx_idx, uint16_t start_addr, uint16_t reg_count)
{
	if (tx_idx >= TX_PER_MODULE || reg_count == 0U) {
		return;
	}

	TxProfileCache *cache = &tx_profile_cache[tx_idx];
	for (uint16_t i = 0; i < reg_count; i++) {
		uint16_t addr = (uint16_t)(start_addr + i);

		if (addr >= TX7332_DELAY_DATA_START && addr <= TX7332_DELAY_DATA_END) {
			uint8_t delay_profile = (uint8_t)(((addr - TX7332_DELAY_DATA_START) / TX7332_DELAY_PROFILE_OFFSET) + 1U);
			if (IsValidProfile(delay_profile)) {
				cache->delay_profiles_mask |= (uint16_t)(1U << (delay_profile - 1U));
			}
		} else if (addr >= TX7332_PATTERN_DATA_START && addr <= TX7332_PATTERN_DATA_END) {
			uint8_t pattern_profile = (uint8_t)(((addr - TX7332_PATTERN_DATA_START) / TX7332_PATTERN_PROFILE_OFFSET) + 1U);
			if (IsValidProfile(pattern_profile)) {
				cache->pattern_profiles_mask |= (uint32_t)(1UL << (pattern_profile - 1U));
			}
		}
	}

	cache->delay_profile_count = __builtin_popcount(cache->delay_profiles_mask);
	cache->pattern_profile_count = __builtin_popcount(cache->pattern_profiles_mask);
}

// Loading a preset, presets.c makes the register writes, so it reports the
// blocks it pushed rather than leaving the profile masks empty.
void profile_cache_note_write(uint8_t tx_idx, uint16_t start_addr, uint16_t reg_count)
{
	cache_profiles_from_register_range(tx_idx, start_addr, reg_count);
}

// Preset modes: same execution-order state OW_CTRL_SET_PROFILE_CYCLE fills in, but
// from the loaded preset.
bool profile_cycle_install(uint8_t profile_count, const uint8_t *order, uint8_t len)
{
	if (order == NULL || profile_count < 1U || profile_count > MAX_PROFILES) return false;
	if (len < 1U || len > MAX_EXECUTION_ORDER) return false;
	if (auto_cycle_is_active()) return false;

	for (uint8_t i = 0; i < len; i++) {
		if (order[i] < 1U || order[i] > profile_count) return false;
	}

	profile_cycle.profile_count = profile_count;
	profile_cycle.exec_order_len = len;
	profile_cycle.current_exec_index = 0;
	for (uint8_t i = 0; i < len; i++) {
		profile_cycle.execution_order[i] = order[i];
	}
	profile_cycle.is_configured = true;
	return true;
}

// Return the next 1-based profile index from execution_order, advancing
// current_exec_index and wrapping back to the start of the order.
static uint8_t get_next_profile_in_cycle(void)
{
	if (!profile_cycle.is_configured || profile_cycle.exec_order_len == 0) {
		return 1; // Default to profile 1 if no cycle configured
	}

	uint8_t next_index = profile_cycle.current_exec_index;
	profile_cycle.current_exec_index = (profile_cycle.current_exec_index + 1) % profile_cycle.exec_order_len;

	return profile_cycle.execution_order[next_index];
}

// Apply the next profile in the cycle (delay + apodization) to all
// configured TX chips and commit it. Called from ISR context (the LORES_TIMER
// compare interrupt in trigger.c, during inter-pulse dead time) and from the
// START_SWTRIG handler before the trigger starts. Returns true on success.
bool apply_next_profile_in_cycle(void)
{
	if (!profile_cycle.is_configured || profile_cycle.exec_order_len == 0) {
		return false;
	}

	uint8_t next_profile = get_next_profile_in_cycle();
	if (!IsValidProfile(next_profile)) {
		return false;
	}

	// Apply delay profile and apodization to this module's TX chips, leaving the
	// active pattern profile fixed. Slaves run this same code against their own
	// transmitters[].
	for (uint8_t txi = 0; txi < TX_PER_MODULE; txi++) {
		TX7332_SetActiveDelayProfile(next_profile, &transmitters[txi], txi);
		TX7332_LoadProfile(&transmitters[txi]);
	}

	return true;
}

// Reset the profile cycle to the beginning and apply the first profile. Called
// at pulse train boundaries so each train independently cycles all profiles.
void reset_profile_cycle_to_start(void)
{
	if (!profile_cycle.is_configured || profile_cycle.exec_order_len == 0) return;

	profile_cycle.current_exec_index = 0;
	apply_next_profile_in_cycle();
}

#ifndef BARE_METAL
// A character of the bootloader's version text ("1.1.0", "1.1.0-rc.3").
static bool bl_version_char(uint8_t c)
{
	return (c >= (uint8_t)'0' && c <= (uint8_t)'9') || (c >= (uint8_t)'A' && c <= (uint8_t)'Z') ||
	       (c >= (uint8_t)'a' && c <= (uint8_t)'z') || c == (uint8_t)'.' || c == (uint8_t)'+' ||
	       c == (uint8_t)'-';
}

// Find the bootloader's USB product string, "OW DFU " FW_VERSION
// (open-lifu-transmitter-bl usbd_desc.c), in its flash, and copy the version
// after it to out. A clinical bootloader's PCROP area (the key) reads as zero
// and sets RDERR, so it is skipped: its bounds are double-word offsets from
// the flash base (FLASH->PCROP1SR/ER), and it is set when start <= end.
// Returns the version's length, 0 if there is none.
static uint16_t bl_version_scan(uint8_t *out, uint16_t max)
{
	static const char marker[] = "OW DFU ";
	const uint32_t marker_len = (uint32_t)sizeof(marker) - 1U;
	const uint32_t strt = FLASH->PCROP1SR & FLASH_PCROP1SR_PCROP1_STRT;
	const uint32_t end = FLASH->PCROP1ER & FLASH_PCROP1ER_PCROP1_END;
	uint32_t pcrop_lo = 1U, pcrop_hi = 0U;   // none: lo > hi
	if (strt <= end) {
		pcrop_lo = FLASH_BASE + (strt << 3);
		pcrop_hi = FLASH_BASE + (end << 3) + 7U;
	}

	uint16_t len = 0U;
	uint32_t matched = 0U;
	for (uint32_t a = BOOTLOADER_ADDRESS; a < APPLICATION_ADDRESS && len < max; a++) {
		if (a >= pcrop_lo && a <= pcrop_hi) {
			if (len > 0U) break;
			a = pcrop_hi;
			matched = 0U;
			continue;
		}
		const uint8_t c = *(const volatile uint8_t *)a;
		if (matched < marker_len) {
			// 'O' is in the marker only once, so a mismatch restarts it.
			matched = (c == (uint8_t)marker[matched]) ? matched + 1U : ((c == (uint8_t)marker[0]) ? 1U : 0U);
		} else if (bl_version_char(c)) {
			out[len++] = c;
		} else if (len > 0U) {
			break;
		} else {
			matched = (c == (uint8_t)marker[0]) ? 1U : 0U;   // the marker with no version
		}
	}
	if (__HAL_FLASH_GET_FLAG(FLASH_FLAG_RDERR)) __HAL_FLASH_CLEAR_FLAG(FLASH_FLAG_RDERR);
	return len;
}
#endif

// The bootloader's version for OW_CMD_BL_VERSION, in bl_version: scanned for
// once, as the bootloader does not change while the application runs. A
// bare-metal image has no bootloader.
static uint16_t bl_version_get(void)
{
#ifdef BARE_METAL
	return 0U;
#else
	static bool scanned = false;
	static uint16_t len = 0U;
	if (!scanned) {
		len = bl_version_scan(bl_version, (uint16_t)sizeof(bl_version));
		scanned = true;
	}
	return len;
#endif
}

static void process_i2c_read_buffer(UartPacket *uartResp, const UartPacket* cmd, uint8_t module_id);
static void process_i2c_forward(UartPacket *uartResp, const UartPacket* cmd, uint8_t module_id);

// The OW_CMD_GET_TEMP reply's value (presets_reported_temperature()); the
// reply points at it after the handler returns.
static float tx_temperature_reply;

static void print_uart_packet(const UartPacket* packet) {
    printf("ID: 0x%04X\r\n", packet->id);
    printf("Packet Type: 0x%02X\r\n", packet->packet_type);
    printf("Command: 0x%02X\r\n", packet->command);
    printf("Data Length: %d\r\n", packet->data_len);
    printf("CRC: 0x%04X\r\n", packet->crc);
    printf("Data: ");
    for (int i = 0; i < packet->data_len; i++) {
        printf("0x%02X ", packet->data[i]);
    }
    printf("\r\n");
}


static void process_i2c_read_buffer(UartPacket *uartResp, const UartPacket* cmd, uint8_t module_id)
{
	uint16_t rx_len = 0;
	uint8_t slave_addr = ModuleManager_GetModule(module_id)->i2c_address;
	I2C_TX_Packet ret_i2c_packet;

	memset(receive_buffer, 0, I2C_BUFFER_SIZE);
	if(module_id == 0){
		printf("No Module found\r\n");
		uartResp->id = cmd->id;
		uartResp->packet_type = OW_ERROR;
		uartResp->command = cmd->command;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		return;
	}else{
		uartResp->id = cmd->id;
		uartResp->packet_type = cmd->packet_type;
		uartResp->command = cmd->command;
		if (cmd->packet_type == OW_TX7332){
			if (cmd->command == OW_TX7332_RREG) {
				uartResp->data_len = 4;
			} else {
				uartResp->data_len = 0;
			}
		} else {
			uartResp->data_len = cmd->data_len;
		}
	}

	rx_len = read_buffer_of_slave_global(slave_addr, receive_buffer, uartResp->data_len);
	printf("Received %d Bytes \r\n", rx_len);
	if(i2c_packet_fromBuffer(receive_buffer, &ret_i2c_packet)){
		uartResp->packet_type = ret_i2c_packet.reserved;
		uartResp->data_len = ret_i2c_packet.data_len;
		uartResp->data = (uint8_t *)ret_i2c_packet.pData;
		// A module's refusal (i2c_slave.c): OW_ERROR, its code the one data
		// byte. Reply with the code where the host reads it.
		if (ret_i2c_packet.reserved == OW_ERROR && ret_i2c_packet.data_len >= 1U) {
			uartResp->reserved = ret_i2c_packet.pData[0];
			uartResp->data_len = 0;
			uartResp->data = NULL;
		}
	} else {
		uartResp->packet_type = OW_ERROR;
	}
}

static void process_i2c_forward(UartPacket *uartResp, const UartPacket* cmd, uint8_t module_id)
{
	I2C_TX_Packet send_i2c_packet;
	uint8_t slave_addr = 0;
	int local_tx_idx = 0;

	if(module_id == 0){
		uartResp->id = cmd->id;
		uartResp->command = cmd->command;
		uartResp->packet_type = OW_ERROR;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		return;
	}

	memset(send_buff, 0, I2C_BUFFER_SIZE);

	slave_addr = ModuleManager_GetModule(module_id)->i2c_address;

	/* For TX7332 commands cmd->addr is the global TX chip index, so we compute
	 * the local chip index within the slave.  For all other packet types
	 * (HWID, PING, VERSION, USR_CFG, etc.) cmd->addr is the module index and
	 * local_tx_idx is unused / irrelevant on the slave, so default to 0. */
	if (cmd->packet_type == OW_TX7332) {
		local_tx_idx = cmd->addr - (module_id * TX_PER_MODULE);
	} else {
		local_tx_idx = 0;
	}

	if(cmd->packet_type == OW_TX7332 && (local_tx_idx<0 || local_tx_idx>1)){
		uartResp->packet_type = OW_ERROR;
		uartResp->command = cmd->command;
	}else {
		if(cmd->data_len > DATA_MAX_SIZE){
			uartResp->packet_type = OW_ERROR;
			uartResp->command = cmd->command;
			uartResp->data_len = 0;
			uartResp->data = NULL;
			return;
		}
		// relay to one of the slaves
		send_i2c_packet.id = cmd->id;
		send_i2c_packet.cmd = cmd->command;
		/* For TX7332 packets the reserved field carries the local chip index.
		 * For all other packet types (PING, VERSION, HWID, USR_CFG, etc.) pass
		 * the original reserved value through so read/write mode is preserved. */
		send_i2c_packet.reserved = (cmd->packet_type == OW_TX7332)
		                           ? (uint8_t)local_tx_idx
		                           : cmd->reserved;
		send_i2c_packet.data_len = cmd->data_len;
		send_i2c_packet.pData = cmd->data;

		uint16_t send_len = i2c_packet_toBuffer(&send_i2c_packet, send_buff);  // rebuild buffer

		if(send_buffer_to_slave_global(slave_addr, send_buff, send_len) != 0) { // send buffer to slave
			uartResp->packet_type = OW_ERROR;
		}else{
			/* DFU and soft-reset commands cause the slave to reboot immediately
			 * after processing.  Attempting an I2C readback on a resetting slave
			 * would block in HAL_I2C_Mem_Read (COMMS_TIMEOUT) then call
			 * Error_Handler, disabling IRQs and spinning until the IWDG fires
			 * (~3.4 s) — which reboots the master.  Skip the readback and return
			 * success: the slave has already accepted the command. */
			if (cmd->command == OW_CMD_DFU || cmd->command == OW_CMD_RESET) {
				uartResp->command  = cmd->command;
				uartResp->addr     = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;
			} else {
				/* USR_CFG write involves a flash erase+program cycle on the slave
				 * which can take up to ~300 ms; give it enough time to finish. */
				uint32_t wait_ms = (cmd->command == OW_CMD_USR_CFG && cmd->reserved == 1) ? 400U : 50U;
#ifdef PRESET_STORE
				/* So does storing or deleting a preset. */
				if (cmd->command == OW_PRESET_COMMIT || cmd->command == OW_PRESET_DELETE) wait_ms = 400U;
#endif
				uint32_t _t0 = HAL_GetTick();
				while ((HAL_GetTick() - _t0) < wait_ms) { /* wait for slave to process */ }
				process_i2c_read_buffer(uartResp, cmd, module_id);
			}
		}
	}	
}

static void ONE_WIRE_ProcessCommand(UartPacket *uartResp, UartPacket *cmd)
{
	uint8_t module_id = 0;

	switch (cmd->command)
	{
		case OW_CMD_PING:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			break;
		case OW_CMD_PONG:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			break;
		case OW_CMD_VERSION:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
            uartResp->data_len = strlen(FW_VERSION_STRING);
            uartResp->data = (uint8_t*)FW_VERSION_STRING;
			break;
		case OW_CMD_ECHO:
			// exact copy
			uartResp->id = cmd->id;
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = cmd->data_len;
			uartResp->data = cmd->data;
			break;
		case OW_CMD_TOGGLE_LED:
			uartResp->id = cmd->id;
			uartResp->command = cmd->command;
			HAL_GPIO_TogglePin(SYSTEM_RDY_GPIO_Port, SYSTEM_RDY_Pin); //no led pins declared
			break;
		case OW_CMD_HWID:
			uartResp->command = OW_CMD_HWID;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			id_words[0] = HAL_GetUIDw0();
			id_words[1] = HAL_GetUIDw1();
			id_words[2] = HAL_GetUIDw2();
			uartResp->data_len = sizeof(id_words);
			uartResp->data = (uint8_t *)&id_words;
			break;
		case OW_CMD_GET_TEMP:
			uartResp->id = cmd->id;
			uartResp->command = cmd->command;
			uartResp->data_len = 4;
			tx_temperature_reply = presets_reported_temperature();
			uartResp->data = (uint8_t *)&tx_temperature_reply;
			break;
		case OW_CMD_GET_AMBIENT:
			uartResp->id = cmd->id;
			uartResp->command = cmd->command;
			uartResp->data_len = 4;
			uartResp->data = (uint8_t *)&ambient_temperature;
			break;
		case OW_CMD_DISCOVERY:
			uartResp->id = cmd->id;
			uartResp->command = cmd->command;
			if(cmd->reserved==0 || cmd->addr < 0x20 || cmd->addr > 0x25){
				printf("Error reserved or addr wrong\r\n");
				uartResp->packet_type = OW_ERROR;
				break;
			}

			// Idempotent (re)claim. Three cases:
			//   - unconfigured                         -> claim this address.
			//   - configured, discovery for OUR id     -> re-confirm (keep address,
			//        adopt the master's address if it somehow changed).
			//   - configured, discovery for another id -> we could not relay it
			//        (no downstream) -> tell the master the chain ended.
			// This lets a master reboot re-enumerate a still-configured chain with
			// no teardown: each slave just re-affirms its existing position.
			if(get_configured() && get_module_ID() != 0 && cmd->reserved != get_module_ID()) {
				uartResp->packet_type = OW_TIMEOUT;
				break;
			}

			if(get_configured() && get_slave_addres() != cmd->addr) {
				// Rare: re-claim with a changed address -> move the I2C listener now
				// (the boot inner-loop only (re)inits I2C while unconfigured).
				set_slave_address(cmd->addr);
				I2C_Slave_Init(cmd->addr);
			} else {
				set_slave_address(cmd->addr);
			}
			set_configured(true);
			set_module_ID(cmd->reserved);
			// Report our operating mode (application firmware) so the master can
			// tell app nodes from bootloader nodes during enumeration.
			uartResp->data_len = 1;
			uartResp->data = &node_mode_byte;
			break;
		case OW_CMD_CLEAR_CONFIG:
			// Drop any stale enumeration state so the master can re-assign a fresh
			// I2C address. Configured nodes relay + clear in comms_onewire_check_received;
			// reaching here means we are an unconfigured (or terminal) node -> just ACK.
			uartResp->id = cmd->id;
			uartResp->command = cmd->command;
			set_configured(false);
			set_module_ID(0);
			set_slave_address(0);
			uartResp->data_len = 0;
			break;
        case OW_CMD_USR_CFG:
            // reserved == 0: READ
            // reserved == 1: WRITE (cmd->data is JSON text)
			uartResp->id = cmd->id;
			uartResp->command = OW_CMD_USR_CFG;
            if (cmd->reserved == 0) {
                const uint8_t *wire_buf = NULL;
                uint16_t wire_len = 0;
                const uint16_t max_payload = (uint16_t)(DATA_MAX_SIZE); 
                if (lifu_cfg_wire_read(&wire_buf, &wire_len, max_payload) != HAL_OK || wire_buf == NULL) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }

                uartResp->data_len = wire_len;
                uartResp->data = (uint8_t *)wire_buf;
            }
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
            else if (cmd->reserved == 1) {
                if (cmd->data == NULL || cmd->data_len == 0) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }

                if (lifu_cfg_wire_write(cmd->data, cmd->data_len) != HAL_OK) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }

                // Return the updated header as an ACK payload.
                const uint8_t *wire_buf = NULL;
                uint16_t wire_len = 0;
                const uint16_t max_payload = (uint16_t)(DATA_MAX_SIZE);
                if (lifu_cfg_wire_read(&wire_buf, &wire_len, max_payload) != HAL_OK || wire_buf == NULL) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }
                uartResp->data_len = (uint16_t)sizeof(lifu_cfg_wire_hdr_t);
                uartResp->data = (uint8_t *)wire_buf;
            }
#endif
            else {
                uartResp->packet_type = OW_ERROR;
                uartResp->data_len = 0;
                uartResp->data = NULL;
            }
            break;
		case OW_CMD_RESET:
			uartResp->id = cmd->id;
			uartResp->command = OW_CMD_RESET;
			module_id = ModuleManager_GetModuleIndex(cmd->addr);
			if (module_id == 0x00){
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;

		    __HAL_LPTIM_CLEAR_FLAG(&RESET_TIMER, LPTIM_FLAG_ARRM | LPTIM_FLAG_CMPM |
		                                          LPTIM_FLAG_EXTTRIG | LPTIM_FLAG_DOWN |
		                                          LPTIM_FLAG_UP    | LPTIM_FLAG_ARROK);
			if( HAL_LPTIM_Counter_Start_IT(&RESET_TIMER, 1500000) != HAL_OK){
					uartResp->packet_type = OW_ERROR;
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_DFU:
			uartResp->id = cmd->id;
			uartResp->command = OW_CMD_DFU;
			module_id = ModuleManager_GetModuleIndex(cmd->addr);
			if (module_id == 0x00){
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;

				_enter_dfu = true;

				__HAL_LPTIM_CLEAR_FLAG(&RESET_TIMER, LPTIM_FLAG_ARRM | LPTIM_FLAG_CMPM |
													LPTIM_FLAG_EXTTRIG | LPTIM_FLAG_DOWN |
													LPTIM_FLAG_UP    | LPTIM_FLAG_ARROK);
				if(HAL_LPTIM_Counter_Start_IT(&RESET_TIMER, 1500000) != HAL_OK){
					uartResp->packet_type = OW_ERROR;
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		default:
			uartResp->addr = 0;
			uartResp->reserved = 0;
			uartResp->data_len = 0;
			uartResp->reserved = OW_INVALID_PACKET;
			uartResp->packet_type = OW_ERROR;
			break;
	}
}

#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
// Push trigger config to every slave.
static bool set_slave_trigger_data(const UartPacket *cmd)
{
	UartPacket fwd_resp;

	for (uint8_t m = 1; m < get_module_count(); m++) {
		memset(&fwd_resp, 0, sizeof(fwd_resp));

		process_i2c_forward(&fwd_resp, cmd, m);
		if (fwd_resp.packet_type == OW_ERROR) {
			//printf("[SWTRIG] module %u rejected the trigger config\r\n", m);
			return false;
		}
	}

	return true;
}
#endif

// Arm (or disarm) pulse-level profile cycling on every slave module.
// Only the master generates a trigger, but the trigger net is shared, so each
// module can advance its own execution order off the same edge.
static bool set_slave_profile_cycles(bool arm)
{
	UartPacket fwd;
	UartPacket fwd_resp;

	for (uint8_t m = 1; m < get_module_count(); m++) {
		memset(&fwd, 0, sizeof(fwd));
		memset(&fwd_resp, 0, sizeof(fwd_resp));

		fwd.packet_type = OW_CONTROLLER;
		fwd.command = OW_CTRL_ARM_PROFILE_CYCLE;
		fwd.addr = m;
		fwd.reserved = arm ? 1U : 0U;   // slave reads this as arm/disarm

		process_i2c_forward(&fwd_resp, &fwd, m);
		if (fwd_resp.packet_type == OW_ERROR) {
			//printf("[AUTO_CYCLE] module %u refused to %s\r\n", m, arm ? "arm" : "disarm");
			return false;
		}
	}

	return true;
}

uint8_t stop_sequence(void)
{
	uint8_t status = stop_trigger_pulse();

	if (auto_cycle_is_active()) {
		auto_cycle_stop();
	}

	// Slaves self-disarm on the trigger gap, but do it explicitly so
	// they cannot react to a stray edge before the next sequence.
	if (profile_cycle.is_configured) {
		(void)set_slave_profile_cycles(false);
	}
	return status;
}

// OW_PRESET_LOADED reply (multi-byte fields LE):
//   [0] 1 if every module holds the same load, else 0 and [1..14] are 0
//   [1] index  [2] duration index  [3..6] train count it resolved to
//   [7..10] settings_crc  [11..14] regs_crc (the replying module's own)
//   [15] modules that do not hold that load, one bit per module (bit 0 is
//        the replying module)
#define PRESET_LOADED_REPLY_LEN 16U
static uint8_t loaded_reply[PRESET_LOADED_REPLY_LEN];

static void put_u32(uint8_t *p, uint32_t v)
{
	for (int i = 0; i < 4; i++) p[i] = (uint8_t)(v >> (8 * i));
}

static uint32_t get_u32(const uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

// A module answers for itself. The master also asks every other module, so a
// raw write that unloaded any one of them reads as nothing loaded. Each
// module checks its own regs_crc at load, so they are compared on what they
// share: index, run length and settings_crc.
static uint16_t preset_loaded_reply(const UartPacket *cmd, uint8_t *reply)
{
	PresetLoaded mine;
	uint8_t missing = 0;
	bool loaded = presets_loaded_info(&mine);
	uint8_t modules = (get_device_role() == ROLE_MASTER) ? get_module_count() : 1U;

	if (!loaded) {
		missing = (uint8_t)((1U << modules) - 1U);
	} else {
		UartPacket fwd = *cmd;
		UartPacket fwd_resp;
		fwd.data_len = 0;
		fwd.data = NULL;
		for (uint8_t m = 1; m < modules; m++) {
			memset(&fwd_resp, 0, sizeof(fwd_resp));
			fwd.addr = m;
			process_i2c_forward(&fwd_resp, &fwd, m);
			const uint8_t *d = fwd_resp.data;
			bool same = fwd_resp.packet_type != OW_ERROR && d != NULL &&
			            fwd_resp.data_len >= PRESET_LOADED_REPLY_LEN && d[0] == 1U &&
			            d[1] == mine.index && d[2] == mine.duration_index &&
			            get_u32(&d[3]) == mine.train_count && get_u32(&d[7]) == mine.settings_crc;
			if (!same) missing |= (uint8_t)(1U << m);
		}
	}

	memset(reply, 0, PRESET_LOADED_REPLY_LEN);
	if (missing == 0U) {
		reply[0] = 1U;
		reply[1] = mine.index;
		reply[2] = mine.duration_index;
		put_u32(&reply[3], mine.train_count);
		put_u32(&reply[7], mine.settings_crc);
		put_u32(&reply[11], mine.regs_crc);
	}
	reply[15] = missing;
	return PRESET_LOADED_REPLY_LEN;
}

// START_SWTRIG, and RESUME_SWTRIG on a paused sequence: either way the next
// train starts from the first profile with the slaves armed before its first edge.
static void start_sequence(UartPacket *uartResp, bool resume)
{
	// The armed start_C decides a START, whether or not a preset is still
	// loaded; checked before anything is armed, so a refusal leaves no state
	// to unwind. In FDA_MODE a preset must be loaded; a standard image with
	// no limits armed runs the host's own configuration. A RESUME is held to
	// shutoff_C instead, by its caller (SR-023).
	if (!resume) {
		uint8_t refused = presets_start_check();
		if (refused != OW_SUCCESS) {
			// static: the reply's data points here after we return.
			static char reason[64];
			uartResp->reserved = refused;
			uartResp->data_len = presets_start_refusal(refused, reason, sizeof(reason));
			uartResp->data = (uint8_t *)reason;
			uartResp->packet_type = OW_ERROR;
			return;
		}
	}

	// Check if auto-cycle should be enabled
	if (profile_cycle.is_configured && profile_cycle.exec_order_len > 0) {
		// Validate: pulse_count must be divisible by number of profiles
		uint32_t pulses_per_profile = 0;
		if (!trigger_pulses_per_profile(profile_cycle.exec_order_len, &pulses_per_profile)) {
			uartResp->packet_type = OW_ERROR;
			return;
		}

		// Apply the first profile immediately before starting
		profile_cycle.current_exec_index = 0;
		if (!apply_next_profile_in_cycle()) {
			uartResp->packet_type = OW_ERROR;
			return;
		}

		// Arm the slaves before the first trigger edge goes out.
		if (!set_slave_profile_cycles(true)) {
			(void)set_slave_profile_cycles(false);
			uartResp->packet_type = OW_ERROR;
			return;
		}

		// Start pulse-level auto-cycle
		if (!tx_overheat_flag) {
			auto_cycle_start(pulses_per_profile);
			bool started = resume ? resume_trigger_pulse()
			                      : start_trigger_pulse() == TRIGGER_STATUS_RUNNING;
			if (!started) {
				uartResp->packet_type = OW_ERROR;
				auto_cycle_stop();
				(void)set_slave_profile_cycles(false);
			}
		}
	} else {
		// Normal mode: single trigger sequence
		if (!tx_overheat_flag) {
			bool started = resume ? resume_trigger_pulse()
			                      : start_trigger_pulse() == TRIGGER_STATUS_RUNNING;
			if (!started) {
				uartResp->packet_type = OW_ERROR;
			}
		}
	}
}

static void CONTROLLER_ProcessCommand(UartPacket *uartResp, UartPacket* cmd)
{
	uint8_t module_id = 0;
	if (cmd->addr >= get_module_count()) {
		uartResp->packet_type = OW_ERROR;
		return;
	}else{
		module_id = (uint8_t)cmd->addr;
	}

	switch (cmd->command)
	{
		case OW_CMD_PING:
			if (module_id == 0x00){
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_VERSION:
			cmd->data_len = strlen(FW_VERSION_STRING); //passing amount to read if forwarding to slave
			if (module_id == 0x00){
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = strlen(FW_VERSION_STRING);
				uartResp->data = (uint8_t*)FW_VERSION_STRING;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_ECHO:
			if (module_id == 0x00){
				// exact copy
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = cmd->data_len;
				uartResp->data = cmd->data;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_TOGGLE_LED:
			if (module_id == 0x00)
			{
				uartResp->data_len = 0;
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				HAL_GPIO_TogglePin(SYSTEM_RDY_GPIO_Port, SYSTEM_RDY_Pin); 
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_HWID:
			cmd->data_len = HW_ID_DATA_LENGTH; //passing amount to read if forwarding to slave
			if (module_id == 0x00)
			{
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				uartResp->reserved = cmd->reserved;
				uartResp->addr = cmd->addr;
				id_words[0] = HAL_GetUIDw0();
				id_words[1] = HAL_GetUIDw1();
				id_words[2] = HAL_GetUIDw2();
				uartResp->data_len = HW_ID_DATA_LENGTH;
				uartResp->data = (uint8_t *)&id_words;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_SIGCHK:
			// The host verifies the signature (SR-021): a slot build sends the
			// signed header the bootloader checked at boot; a bare-metal build
			// has none and says so.
			cmd->data_len = sizeof(sigchk_reply); //passing amount to read if forwarding to slave
			if (module_id == 0x00)
			{
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				uartResp->reserved = cmd->reserved;
				uartResp->addr = cmd->addr;
#ifdef BARE_METAL
				sigchk_reply[0] = SIGCHK_BARE_METAL;
				uartResp->data_len = 1U;
#else
				sigchk_reply[0] = SIGCHK_SLOT_IMAGE;
				memcpy(&sigchk_reply[1], (const void *)APPLICATION_ADDRESS, SIGCHK_HEADER_LEN);
				uartResp->data_len = sizeof(sigchk_reply);
#endif
				uartResp->data = sigchk_reply;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_BL_VERSION:
			// The installed bootloader's version (SR-021), so the host learns
			// it without entering DFU. Empty if none is found.
			cmd->data_len = BL_VERSION_MAX_LEN; //passing amount to read if forwarding to slave
			if (module_id == 0x00)
			{
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				uartResp->reserved = cmd->reserved;
				uartResp->addr = cmd->addr;
				uartResp->data_len = bl_version_get();
				uartResp->data = bl_version;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_GET_TEMP:
			cmd->data_len = TEMPERATURE_DATA_LENGTH; //passing amount to read if forwarding to slave
			if (module_id == 0){
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				uartResp->data_len = TEMPERATURE_DATA_LENGTH;
				tx_temperature_reply = presets_reported_temperature();
				uartResp->data = (uint8_t *)&tx_temperature_reply;
			}else{
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_GET_AMBIENT:
			cmd->data_len = TEMPERATURE_DATA_LENGTH; //passing amount to read if forwarding to slave
			if (module_id == 0){
				uartResp->id = cmd->id;
				uartResp->command = cmd->command;
				uartResp->data_len = TEMPERATURE_DATA_LENGTH;
				uartResp->data = (uint8_t *)&ambient_temperature;
			}else{
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CTRL_START_SWTRIG:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;

			// Paused: resume it or stop it; starting over is a STOP first.
			if (get_trigger_status() == TRIGGER_STATUS_PAUSED) {
				uartResp->packet_type = OW_ERROR;
				break;
			}
			start_sequence(uartResp, false);
			break;
		case OW_CTRL_PAUSE_SWTRIG:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			// GET_SWTRIG shows when it lands: RUNNING until then, or
			// STOPPED if the final train ran out instead.
			if (!pause_trigger_pulse()) {
				uartResp->packet_type = OW_ERROR;
			}
			break;
		case OW_CTRL_RESUME_SWTRIG:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			// Not landed yet: withdraw the pause, the run never stopped.
			if (get_trigger_status() == TRIGGER_STATUS_RUNNING) {
				if (!resume_trigger_pulse()) {
					uartResp->packet_type = OW_ERROR;
				}
				break;
			}
			// Nothing paused to resume. After a timeout the status is TIMEOUT, so
			// that is refused here too.
			if (get_trigger_status() != TRIGGER_STATUS_PAUSED) {
				uartResp->packet_type = OW_ERROR;
				break;
			}
			// Refused while hot, unlike START, with the same codes START gives:
			// the pause stays for a later resume. The global overheat trip, then
			// the armed shutoff_C or a stale reading, as a running sequence would
			// be stopped by; start_C does not apply to a resume (SR-023).
			uint8_t hot = tx_overheat_flag ? OW_TEMP_TOO_HIGH : presets_shutoff_check();
			if (hot != OW_SUCCESS) {
				uartResp->reserved = hot;
				uartResp->packet_type = OW_ERROR;
				break;
			}
			start_sequence(uartResp, true);
			break;
		case OW_CTRL_STOP_SWTRIG:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			if (stop_sequence() != TRIGGER_STATUS_READY)
			{
				uartResp->packet_type = OW_ERROR;
			}
			break;
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
		case OW_CTRL_SET_SWTRIG:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;

			if (module_id == 0x00) {
				// Clear any current trigger configs. Multi-profile solutions send
				// OW_CTRL_SET_PROFILE_CYCLE again after this command.
				auto_cycle_stop();
				trigger_slave_disarm();   // no-op on the master
				profile_cycle.is_configured = false;
				profile_cycle.exec_order_len = 0;
				profile_cycle.current_exec_index = 0;

				if(!set_trigger_data((char *)cmd->data, cmd->data_len))
				{
					uartResp->packet_type = OW_ERROR;
				}else{
					if (get_device_role() == ROLE_MASTER && !set_slave_trigger_data(cmd)) {
						uartResp->packet_type = OW_ERROR;
					}

					// refresh state
					if(!get_trigger_data(retTriggerJson, 0xFF))
					{
						uartResp->packet_type = OW_ERROR;
					}else{
						uartResp->data_len = strlen(retTriggerJson);
						uartResp->data = (uint8_t *)retTriggerJson;
					}
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}

			break;
#endif
		case OW_CTRL_GET_SWTRIG:
			// refresh state
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			
			if (module_id != 0){
				// trigger is only on master
				uartResp->packet_type = OW_ERROR;
				uartResp->data = NULL;
				break;
			}

			if(!get_trigger_data(retTriggerJson, 0xFF))
			{
				uartResp->packet_type = OW_ERROR;
				break;
			}

			uartResp->data_len = strlen(retTriggerJson);
			uartResp->data = (uint8_t *)retTriggerJson;
			break;
		case OW_CTRL_GET_MODULE_COUNT:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;

			if (module_id == 0){
				module_count = get_module_count();
				uartResp->data_len = 1;
				uartResp->data = (uint8_t *)&module_count;
			}else{
                uartResp->packet_type = OW_ERROR;
                uartResp->data_len = 0;
                uartResp->data = NULL;
			}
			break;
		case OW_CTRL_GET_MODULE_MODE:
			// addr = module index (validated < module_count at function entry).
			// Returns the NodeMode (app vs bootloader) recorded during enumeration.
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			module_mode_byte = ModuleManager_GetModuleMode(module_id);
			uartResp->data_len = 1;
			uartResp->data = &module_mode_byte;
			break;
		case OW_CTRL_ENUMERATE:
			// Master-only: re-run the robust enumeration (clear-config broadcast +
			// discovery walk) on demand, then return the new module count.
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			if (module_id == 0){
				module_count = master_reenumerate();
				uartResp->data_len = 1;
				uartResp->data = (uint8_t *)&module_count;
			}else{
				uartResp->packet_type = OW_ERROR;
				uartResp->data_len = 0;
				uartResp->data = NULL;
			}
			break;
        case OW_CMD_USR_CFG:
			if (module_id != 0x00)
			{
				process_i2c_forward(uartResp, cmd, module_id);
				return;
			}
            // reserved == 0: READ
            // reserved == 1: WRITE (cmd->data is JSON text)
            if (cmd->reserved == 0) {
                const uint8_t *wire_buf = NULL;
                uint16_t wire_len = 0;
                const uint16_t max_payload = (uint16_t)(DATA_MAX_SIZE);
                if (lifu_cfg_wire_read(&wire_buf, &wire_len, max_payload) != HAL_OK || wire_buf == NULL) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }

                uartResp->data_len = wire_len;
                uartResp->data = (uint8_t *)wire_buf;
            }
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
            else if (cmd->reserved == 1) {
                if (cmd->data == NULL || cmd->data_len == 0) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }

                if (lifu_cfg_wire_write(cmd->data, cmd->data_len) != HAL_OK) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }

                // Return the updated header as an ACK payload.
                const uint8_t *wire_buf = NULL;
                uint16_t wire_len = 0;
                const uint16_t max_payload = (uint16_t)(DATA_MAX_SIZE);
                if (lifu_cfg_wire_read(&wire_buf, &wire_len, max_payload) != HAL_OK || wire_buf == NULL) {
                    uartResp->packet_type = OW_ERROR;
                    uartResp->data_len = 0;
                    uartResp->data = NULL;
                    break;
                }
                uartResp->data_len = (uint16_t)sizeof(lifu_cfg_wire_hdr_t);
                uartResp->data = (uint8_t *)wire_buf;
            }
#endif
            else {
                uartResp->packet_type = OW_ERROR;
                uartResp->data_len = 0;
                uartResp->data = NULL;
            }
            break;
		case OW_CMD_RESET:
			if (module_id == 0x00){
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;

				__HAL_LPTIM_CLEAR_FLAG(&RESET_TIMER, LPTIM_FLAG_ARRM | LPTIM_FLAG_CMPM |
													  LPTIM_FLAG_EXTTRIG | LPTIM_FLAG_DOWN |
													  LPTIM_FLAG_UP    | LPTIM_FLAG_ARROK);
				if( HAL_LPTIM_Counter_Start_IT(&RESET_TIMER, 1500000) != HAL_OK){
						uartResp->packet_type = OW_ERROR;
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_DFU:
			if (module_id == 0x00){
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;

#ifndef BARE_METAL
				// Under the bootloader, DFU is its DFU: the STM32 ROM loader takes
				// unsigned images and is not built into this image (SR-021).
				if (cmd->reserved == PRESET_POLICY_DFU_ROM_LOADER) {
					uartResp->reserved = OW_INVALID_PACKET;
					uartResp->packet_type = OW_ERROR;
					break;
				}
#endif
				_enter_dfu = true;

				__HAL_LPTIM_CLEAR_FLAG(&RESET_TIMER, LPTIM_FLAG_ARRM | LPTIM_FLAG_CMPM |
													LPTIM_FLAG_EXTTRIG | LPTIM_FLAG_DOWN |
													LPTIM_FLAG_UP    | LPTIM_FLAG_ARROK);
				if(HAL_LPTIM_Counter_Start_IT(&RESET_TIMER, 1500000) != HAL_OK){
					uartResp->packet_type = OW_ERROR;
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_CMD_ASYNC:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			
			if (module_id != 0){
				// trigger is only on master
				uartResp->packet_type = OW_ERROR;
				uartResp->data = NULL;
				break;
			}
			
			if(cmd->data_len == 1){
				async_enabled = cmd->data[0] == 1? true: false;
			}
			uartResp->reserved = async_enabled?1:0;
			uartResp->data_len = 0;
			break;
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
		case OW_CTRL_SET_PATTERN_PROFILE:
		{
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;

			if (cmd->data_len < 1U || cmd->addr >= get_tx_chip_count()) {
				uartResp->packet_type = OW_ERROR;
				return;
			}

			if (module_id == 0x00) {
				uint8_t profile = cmd->data[0];
				if (!IsValidProfile(profile)) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				for (uint8_t i = 0; i < TX_PER_MODULE; i++) {
					// Pattern profile selector is 0-based in the TX7332 registers.
					TX7332_WriteReg(&transmitters[i], PATTERN_PROFILE_SELECT_REG_G1, (profile - 1U) & PATTERN_PROFILE_SELECT_MASK);
					TX7332_WriteReg(&transmitters[i], PATTERN_PROFILE_SELECT_REG_G2, (profile - 1U) & PATTERN_PROFILE_SELECT_MASK);

					// Commit selector changes on-chip (self-clearing LOAD_PROF bit).
					TX7332_LoadProfile(&transmitters[i]);
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}

			break;
		}
#endif
		case OW_CTRL_GET_PATTERN_PROFILE:
		{
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;

			if (cmd->addr >= get_tx_chip_count()) {
				uartResp->packet_type = OW_ERROR;
				return;
			}

			if (module_id == 0x00) {
				uint32_t pattern_sel_g1 = TX7332_ReadReg(&transmitters[0], PATTERN_PROFILE_SELECT_REG_G1);
				uint32_t pattern_sel_g2 = TX7332_ReadReg(&transmitters[0], PATTERN_PROFILE_SELECT_REG_G2);

				uint8_t pattern_g1 = (uint8_t)(pattern_sel_g1 & PATTERN_PROFILE_SELECT_MASK);
				uint8_t pattern_g2 = (uint8_t)(pattern_sel_g2 & PATTERN_PROFILE_SELECT_MASK);

				// Pattern selector is 0-based in hardware; convert to 1-based for host.
				if ((pattern_g1 != pattern_g2) || !IsValidProfile(pattern_g1 + 1U)) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				selected_profile_response = pattern_g1 + 1U;
				uartResp->data = &selected_profile_response;
				uartResp->data_len = 1;
			} else {
				cmd->data_len = 1;  // bytes for the slave to hand back
				process_i2c_forward(uartResp, cmd, module_id);
			}

			break;
		}
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
		case OW_CTRL_SET_DELAY_PROFILE:
		{
			if (module_id == 0x00){
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;

				if (cmd->addr >= get_tx_chip_count()) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				if (cmd->data_len < 1U) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				uint8_t profile = *((uint8_t *)cmd->data);
				if (!IsValidProfile(profile)) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				// This module's chips only; slaves apply their own via the forward.
				for (uint8_t i = 0; i < TX_PER_MODULE; i++) {
					TX7332_SetActiveDelayProfile(profile, &transmitters[i], i);
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}

			break;
		}
#endif
		case OW_CTRL_GET_DELAY_PROFILE:
		{
			if (module_id == 0x00){	
				uartResp->command = cmd->command;
				uartResp->addr = cmd->addr;
				uartResp->reserved = cmd->reserved;
				uartResp->data_len = 0;

				if (cmd->addr >= get_tx_chip_count()) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				uint8_t profile = 0U;
				if (!TX7332_GetActiveDelayProfile(&transmitters[cmd->addr], &profile) ||
					!IsValidProfile(profile)) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				selected_profile_response = profile;
				uartResp->data = &selected_profile_response;
				uartResp->data_len = 1;
				break;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		}
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
		case OW_CTRL_SET_PROFILE_CYCLE:
		{
			// Receives execution_order and pre-computed apodization registers
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;

			// Prevent cycle config changes while auto-cycle is running
			if (auto_cycle_is_active()) {
				uartResp->packet_type = OW_ERROR;
				return;
			}

			// Every module keeps its own copy of the execution order and apodizations,
			// so the host configures each slave.
			if (module_id == 0x00) {
				if (cmd->data_len < PROFILE_CYCLE_HEADER_LEN) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				uint8_t *payload = (uint8_t *)cmd->data;
				uint8_t n_profiles = payload[0];
				uint8_t n_chips = payload[1];
				uint8_t exec_order_len = payload[2];

				// Validate ranges
				if (n_profiles < 1 || n_profiles > MAX_PROFILES ||
					n_chips < 1 || n_chips > TX_PER_MODULE ||
					exec_order_len < 1 || exec_order_len > MAX_EXECUTION_ORDER) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				uint16_t expected_size = PROFILE_CYCLE_HEADER_LEN + (uint16_t)exec_order_len +
					((uint16_t)n_profiles * (uint16_t)n_chips * (uint16_t)sizeof(uint32_t));
				if (cmd->data_len < expected_size) {
					uartResp->packet_type = OW_ERROR;
					return;
				}

				profile_cycle.profile_count = n_profiles;
				profile_cycle.exec_order_len = exec_order_len;
				profile_cycle.current_exec_index = 0;

				// Extract execution_order indices (1-based)
				const uint8_t *exec_order_ptr = &payload[PROFILE_CYCLE_HEADER_LEN];
				for (uint8_t i = 0; i < exec_order_len; i++) {
					uint8_t profile_idx = exec_order_ptr[i];
					if (profile_idx < 1 || profile_idx > n_profiles) {
						uartResp->packet_type = OW_ERROR;
						return;
					}
					profile_cycle.execution_order[i] = profile_idx;
				}

				// Extract pre-computed apodization registers per profile per chip (little-endian uint32)
				uint8_t *apod_data_ptr = &payload[PROFILE_CYCLE_HEADER_LEN + exec_order_len];
				for (uint8_t p = 0; p < n_profiles; p++) {
					for (uint8_t c = 0; c < n_chips; c++) {
						uint8_t *reg_ptr = &apod_data_ptr[(p * n_chips + c) * sizeof(uint32_t)];
						apod_registers[p][c] = (uint32_t)reg_ptr[0]
							| ((uint32_t)reg_ptr[1] << 8)
							| ((uint32_t)reg_ptr[2] << 16)
							| ((uint32_t)reg_ptr[3] << 24);
					}
				}

				profile_cycle.is_configured = true;
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}

			// Success response
			break;
		}
#endif
		case OW_CTRL_ARM_PROFILE_CYCLE:
		{
			// Master -> slave only. Arm this module to advance its
			// execution order off the shared trigger line.
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;

			if (module_id != 0 || get_device_role() == ROLE_MASTER) {
				uartResp->packet_type = OW_ERROR;
				return;
			}

			if (cmd->reserved == 0) {
				trigger_slave_disarm();
				break;
			}

			if (!profile_cycle.is_configured || profile_cycle.exec_order_len == 0) {
				uartResp->packet_type = OW_ERROR;
				return;
			}

			// Same formula the master runs, over the trigger config it fanned
			// out to us and our own execution order.
			uint32_t pulses_per_profile = 0;
			if (!trigger_pulses_per_profile(profile_cycle.exec_order_len, &pulses_per_profile) ||
				!trigger_slave_arm(pulses_per_profile)) {
				uartResp->packet_type = OW_ERROR;
				return;
			}

			// Start on the same profile the master applied before triggering.
			reset_profile_cycle_to_start();
			break;
		}
		case OW_PRESET_GET: {
			// Bounded reply out of this module's own presets, so never forwarded:
			//   [0] count [1] index [2] chips [3] profiles
			//   [4..7] settings_crc  [8..11] regs_crc computed now  [12..15] regs_crc stored
			//   [16] id_len [17..] id
			//   [17+id_len] n, then n x u32 train counts to choose from
			//   then i16 start_c_x10, i16 shutoff_c_x10                  (all LE)
			//   then the blob's module, and the modules its preset spans
			static uint8_t reply[17U + PRESET_ID_MAX + 1U + 4U * PRESET_TRAIN_SEL_MAX + 4U + 2U];
			Preset preset;
			bool found = presets_get(cmd->reserved, &preset);
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			if (module_id != 0 || !found) {
				uartResp->reserved = OW_INVALID_PACKET;
				// Say whether the slot is empty, owned by the preset before it,
				// or holds something that no longer parses.
				if (module_id == 0) {
					uint8_t state = presets_slot_state(cmd->reserved);
					uartResp->reserved = (state == OW_SUCCESS) ? OW_BAD_CRC : state;
				}
				uartResp->packet_type = OW_ERROR;
				return;
			}
			// Both the live CRC and the stored one go back, so the host can see a
			// self-check failure rather than just be refused; LOAD still refuses.
			uint32_t regs_crc = presets_regs_crc(&preset);
			size_t id_len = preset.id_len;   // presets_get() keeps it within PRESET_ID_MAX
			reply[0] = presets_count();
			reply[1] = cmd->reserved;
			reply[2] = preset.chip_count;
			reply[3] = preset.profile_count;
			for (int i = 0; i < 4; i++) {
				reply[4 + i] = (uint8_t)(preset.settings_crc >> (8 * i));
				reply[8 + i] = (uint8_t)(regs_crc >> (8 * i));
				reply[12 + i] = (uint8_t)(preset.regs_crc >> (8 * i));
			}
			reply[16] = (uint8_t)id_len;
			memcpy(&reply[17], preset.id, id_len);
			uint8_t n_sel = preset.train_count_len;
			if (n_sel > PRESET_TRAIN_SEL_MAX) n_sel = PRESET_TRAIN_SEL_MAX;
			size_t pos = 17U + id_len;
			reply[pos++] = n_sel;
			for (uint8_t s = 0; s < n_sel; s++) {
				uint32_t trains = presets_train_count(&preset, s);
				for (int i = 0; i < 4; i++) {
					reply[pos++] = (uint8_t)(trains >> (8 * i));
				}
			}
			reply[pos++] = (uint8_t)((uint16_t)preset.start_c_x10);
			reply[pos++] = (uint8_t)((uint16_t)preset.start_c_x10 >> 8);
			reply[pos++] = (uint8_t)((uint16_t)preset.shutoff_c_x10);
			reply[pos++] = (uint8_t)((uint16_t)preset.shutoff_c_x10 >> 8);
			reply[pos++] = preset.module;
			reply[pos++] = preset.modules;
			uartResp->data_len = (uint16_t)pos;
			uartResp->data = reply;
			break;
		}
		case OW_PRESET_LOAD:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			// Payload: duration index u32 LE -- which of the preset's
			// pulse-train counts to run -- then the regs_crc and settings_crc
			// the host expects. Run length rides here rather than needing
			// SET_SWTRIG, which FDA_MODE refuses; the CRCs
			// are what make the load refuse a preset the host and image
			// disagree about, in its registers or anywhere else in its file.
			// No payload unloads: the host clears a load whose other half, the
			// console's select, did not go through.
			if (cmd->data_len != 0U && (cmd->data == NULL || cmd->data_len != 12U)) {
				if (module_id == 0x00) (void)presets_unload();
				uartResp->reserved = OW_INVALID_PACKET;
				uartResp->packet_type = OW_ERROR;
				return;
			}
			if (module_id == 0x00) {
				if (cmd->data_len == 0U) {
					if (!presets_unload()) {
						uartResp->reserved = OW_PRESET_BUSY;
						uartResp->packet_type = OW_ERROR;
						return;
					}
					break;
				}
				uint32_t duration = 0U, crc = 0U, settings = 0U;
				for (int i = 0; i < 4; i++) {
					duration |= (uint32_t)cmd->data[i] << (8 * i);
					crc |= (uint32_t)cmd->data[4 + i] << (8 * i);
					settings |= (uint32_t)cmd->data[8 + i] << (8 * i);
				}
				// Each module programs its own TX7332 chips from its own copy
				// of the preset, so slaves get the same command forwarded.
				if (!presets_load(cmd->reserved, duration, crc, settings)) {
					// Say so when it was the host and the image disagreeing.
					Preset preset;
					if (presets_get(cmd->reserved, &preset) &&
					    (crc != presets_regs_crc(&preset) || settings != preset.settings_crc)) {
						uartResp->reserved = OW_BAD_CRC;
					}
					uartResp->packet_type = OW_ERROR;
					return;
				}
			} else {
				process_i2c_forward(uartResp, cmd, module_id);
			}
			break;
		case OW_PRESET_LOADED:
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			if (module_id != 0) {
				// One module's own state, for diagnostics.
				process_i2c_forward(uartResp, cmd, module_id);
				break;
			}
			uartResp->data_len = preset_loaded_reply(cmd, loaded_reply);
			uartResp->data = loaded_reply;
			break;
		case OW_CTRL_GET_THERMAL_LIMITS:
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
		case OW_CTRL_SET_THERMAL_LIMITS:
		case OW_CTRL_CLEAR_THERMAL_LIMITS:
#endif
		{
			// The master's limits are the ones that act (thermal_limits.h).
			static uint8_t limits_reply[8];
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			uint8_t result = (module_id == 0x00) ? OW_SUCCESS : OW_INVALID_PACKET;
#ifndef FDA_MODE
			uint8_t status = get_trigger_status();
			bool running = status == TRIGGER_STATUS_RUNNING || status == TRIGGER_STATUS_PAUSED;
			// Like a raw write, SET and CLEAR unload a loaded preset, even when
			// the handler then refuses them: the preset's limits are part of what
			// it was checked as. Not while a sequence runs or is paused: it keeps its
			// load and limits, and resumes on them.
			if (result == OW_SUCCESS && cmd->command != OW_CTRL_GET_THERMAL_LIMITS && !running) {
				(void)presets_unload();
			}
			if (result == OW_SUCCESS && cmd->command == OW_CTRL_SET_THERMAL_LIMITS) {
				// Payload: start_C and shutoff_C, i16 tenths of a degree C, then
				// treatment_timeout_s, u16 (0: none), all LE.
				result = OW_INVALID_PACKET;
				if (cmd->data != NULL && cmd->data_len == 6U) {
					int16_t start = (int16_t)(cmd->data[0] | ((uint16_t)cmd->data[1] << 8));
					int16_t shutoff = (int16_t)(cmd->data[2] | ((uint16_t)cmd->data[3] << 8));
					uint16_t timeout_s = (uint16_t)(cmd->data[4] | ((uint16_t)cmd->data[5] << 8));
					result = thermal_limits_set(start, shutoff, timeout_s, running);
				}
			} else if (result == OW_SUCCESS && cmd->command == OW_CTRL_CLEAR_THERMAL_LIMITS) {
				result = thermal_limits_clear(running);
			}
#endif
			if (result != OW_SUCCESS) {
				uartResp->reserved = result;
				uartResp->packet_type = OW_ERROR;
				return;
			}
			// Every reply carries what is armed now, so SET and CLEAR confirm it.
			ThermalLimits armed;
			thermal_limits_get(&armed);
			limits_reply[0] = armed.source;
			limits_reply[1] = armed.preset_index;
			limits_reply[2] = (uint8_t)((uint16_t)armed.start_c_x10);
			limits_reply[3] = (uint8_t)((uint16_t)armed.start_c_x10 >> 8);
			limits_reply[4] = (uint8_t)((uint16_t)armed.shutoff_c_x10);
			limits_reply[5] = (uint8_t)((uint16_t)armed.shutoff_c_x10 >> 8);
			limits_reply[6] = (uint8_t)armed.treatment_timeout_s;
			limits_reply[7] = (uint8_t)(armed.treatment_timeout_s >> 8);
			uartResp->data_len = sizeof(limits_reply);
			uartResp->data = limits_reply;
			break;
		}
		case OW_PRESET_INFO: {
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			if (module_id != 0x00) {
				cmd->data_len = PRESET_HEADER_LEN;   // the reply to read back from the module
				process_i2c_forward(uartResp, cmd, module_id);
				break;
			}
			const uint8_t *header = presets_header(cmd->reserved);
			if (header == NULL) {
				uartResp->reserved = presets_have_slots() ? OW_PRESET_EMPTY : OW_PRESET_NO_ROOM;
				if (cmd->reserved >= presets_count()) uartResp->reserved = OW_INVALID_PACKET;
				uartResp->packet_type = OW_ERROR;
				return;
			}
			uartResp->data = (uint8_t *)header;   // read-only flash; the reply is sent from it
			uartResp->data_len = PRESET_HEADER_LEN;
			break;
		}
#ifdef PRESET_STORE
		case OW_PRESET_CAPACITY: {
			// What there is to fill, from this module's own slots like GET:
			//   [0] slots [1] free slots [2..3] slot size [4..5] largest blob (LE)
			static uint8_t capacity_reply[6];
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			if (module_id != 0) {
				uartResp->reserved = OW_INVALID_PACKET;
				uartResp->packet_type = OW_ERROR;
				return;
			}
			capacity_reply[0] = presets_have_slots() ? (uint8_t)PRESET_SLOTS : 0U;
			capacity_reply[1] = presets_free_slots();
			capacity_reply[2] = (uint8_t)(PRESET_SLOT_SIZE & 0xFFU);
			capacity_reply[3] = (uint8_t)(PRESET_SLOT_SIZE >> 8);
			capacity_reply[4] = (uint8_t)(PRESET_BLOB_MAX & 0xFFU);
			capacity_reply[5] = (uint8_t)(PRESET_BLOB_MAX >> 8);
			uartResp->data_len = sizeof(capacity_reply);
			uartResp->data = capacity_reply;
			break;
		}
		case OW_PRESET_WRITE:
		case OW_PRESET_COMMIT:
		case OW_PRESET_DELETE: {
			uartResp->command = cmd->command;
			uartResp->addr = cmd->addr;
			uartResp->reserved = cmd->reserved;
			uartResp->data_len = 0;
			// Each module keeps its own presets, so slaves get the same command.
			if (module_id != 0x00) {
				process_i2c_forward(uartResp, cmd, module_id);
				break;
			}
			uint8_t result = OW_INVALID_PACKET;
			if (cmd->command == OW_PRESET_WRITE) {
				// Payload: offset u16 LE, then that part of the slot image.
				if (cmd->data != NULL && cmd->data_len > 2U) {
					uint32_t offset = (uint32_t)cmd->data[0] | ((uint32_t)cmd->data[1] << 8);
					result = presets_stage(cmd->reserved, offset, &cmd->data[2],
					                       (uint16_t)(cmd->data_len - 2U));
				}
			} else if (cmd->command == OW_PRESET_COMMIT) {
				// Payload: length u32 and CRC-32 u32 of the whole slot image, both LE.
				if (cmd->data != NULL && cmd->data_len == 8U) {
					uint32_t len = 0U, crc = 0U;
					for (int i = 0; i < 4; i++) {
						len |= (uint32_t)cmd->data[i] << (8 * i);
						crc |= (uint32_t)cmd->data[4 + i] << (8 * i);
					}
					result = presets_commit(cmd->reserved, len, crc);
				}
			} else {
				result = presets_delete(cmd->reserved);
			}
			if (result != OW_SUCCESS) {
				uartResp->reserved = result;
				uartResp->packet_type = OW_ERROR;
				return;
			}
			break;
		}
#endif
		default:
			uartResp->addr = 0;
			uartResp->reserved = OW_INVALID_PACKET;
			uartResp->data_len = 0;
			uartResp->packet_type = OW_ERROR;
			break;
	}

}

static void TX7332_ProcessCommand(UartPacket *uartResp, UartPacket* cmd)
{
	uint8_t module_id = 0;
	uint16_t reg_address = 0;
	uint32_t reg_value = 0;
	static uint32_t reg_data_buff[REG_DATA_LEN];
	int reg_count = 0;

	uartResp->id = cmd->id;
	uartResp->command = cmd->command;

	switch (cmd->command)
	{
	case OW_TX7332_ENUM:
		// send array of tx chip counts 0,1,2,3,4,...
		uartResp->command = OW_TX7332_ENUM;
		uartResp->addr = cmd->addr;
		// Here we will have the array for all tx chips with 0,1 on the controller
		// and 2,3 on the first slave in the chain and so on
		uartResp->reserved = (uint8_t)get_tx_chip_count();
		uartResp->data_len = 0;
		uartResp->data = NULL;
		break;
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
	case OW_TX7332_DEMO:
		uartResp->command = OW_TX7332_DEMO;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		uartResp->addr = cmd->addr;
		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			write_demo_registers(&transmitters[cmd->addr]);
	    }else{
			process_i2c_forward(uartResp, cmd, module_id);
		}

		uartResp->reserved = (uint8_t)get_tx_chip_count();
		break;
	case OW_TX7332_WREG:
		uartResp->command = OW_TX7332_WREG;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		if(cmd->data_len != 6 || cmd->addr >= get_tx_chip_count()){
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_address = cmd->data[0] | (cmd->data[1] << 8);
			// Unpack 32-bit value (next 4 bytes, little-endian)
			reg_value = cmd->data[2] | (cmd->data[3] << 8) | (cmd->data[4] << 16) | (cmd->data[5] << 24);

			TX7332_WriteReg(&transmitters[cmd->addr], reg_address, reg_value);
			cache_profiles_from_register_range(cmd->addr, reg_address, 1U);
		}
		else
		{
			process_i2c_forward(uartResp, cmd, module_id);
		}

		break;
#endif
	case OW_TX7332_RREG:
		uartResp->command = OW_TX7332_RREG;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		if(cmd->data_len != 2 || cmd->addr >= get_tx_chip_count()){
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_address = cmd->data[0] | (cmd->data[1] << 8);
			reg_value = 0;

			reg_value = TX7332_ReadReg(&transmitters[cmd->addr], reg_address);
			memset(reg_data_buff,0,REG_DATA_LEN*sizeof(reg_value));

			// Package response
			reg_data_buff[0] = reg_value;

			uartResp->data_len = sizeof(reg_value);
			uartResp->data = (uint8_t*)reg_data_buff;
		}else{
			process_i2c_forward(uartResp, cmd, module_id);
		}
		break;
#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
	case OW_TX7332_WBLOCK:
		uartResp->command = OW_TX7332_WBLOCK;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		if(cmd->data_len <= 6 || cmd->addr >= get_tx_chip_count()){
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_address = cmd->data[0] | (cmd->data[1] << 8);
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_count = cmd->data[2];
			// byte [3] dummy byte
			// Check if the actual data length matches expected length
			if(cmd->data_len != (4 + (4 * reg_count)))
			{
				// printf("Invalid data size does not match \r\n");
				uartResp->packet_type = OW_ERROR;
				break;
			}


			memset(reg_data_buff,0,REG_DATA_LEN*sizeof(reg_value));

			memcpy((uint8_t*)reg_data_buff, &cmd->data[4], sizeof(uint32_t) * reg_count);
			if(!TX7332_WriteBulk(&transmitters[cmd->addr], reg_address, reg_data_buff, reg_count)){
				uartResp->packet_type = OW_ERROR;
				break;
			}
			cache_profiles_from_register_range(cmd->addr, reg_address, (uint8_t)reg_count);
		}else{
			process_i2c_forward(uartResp, cmd, module_id);
		}

		break;
	case OW_TX7332_VWREG:
		uartResp->command = OW_TX7332_VWREG;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		if(cmd->data_len != 6 || cmd->addr >= get_tx_chip_count()){
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_address = cmd->data[0] | (cmd->data[1] << 8);
			// Unpack 32-bit value (next 4 bytes, little-endian)
			reg_value = cmd->data[2] | (cmd->data[3] << 8) | (cmd->data[4] << 16) | (cmd->data[5] << 24);

			if(!TX7332_WriteVerify(&transmitters[cmd->addr], reg_address, reg_value))
			{
				uartResp->packet_type = OW_ERROR;
			} else {
				cache_profiles_from_register_range(cmd->addr, reg_address, 1U);
			}
		}else{
			process_i2c_forward(uartResp, cmd, module_id);
		}

		break;
	case OW_TX7332_VWBLOCK:
		uartResp->command = OW_TX7332_VWBLOCK;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		if(cmd->data_len <= 6 || cmd->addr >= get_tx_chip_count()){
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_address = cmd->data[0] | (cmd->data[1] << 8);
			// Unpack 16-bit address (first 2 bytes, little-endian)
			reg_count = cmd->data[2];
			// byte [3] dummy byte
			// Check if the actual data length matches expected length
			if(cmd->data_len != (4 + (4 * reg_count)))
			{
				// printf("Invalid data size does not match \r\n");
				uartResp->packet_type = OW_ERROR;
				break;
			}


			memset(reg_data_buff,0,REG_DATA_LEN*sizeof(reg_value));

			memcpy((uint8_t*)reg_data_buff, &cmd->data[4], sizeof(uint32_t) * reg_count);
			if(!TX7332_WriteBulkVerify(&transmitters[cmd->addr], reg_address, reg_data_buff, reg_count)){
				uartResp->packet_type = OW_ERROR;
				break;
			}
			cache_profiles_from_register_range(cmd->addr, reg_address, (uint8_t)reg_count);
		}else{
			process_i2c_forward(uartResp, cmd, module_id);
		}
		break;
#endif
	case OW_TX7332_STATUS:
		uartResp->command = OW_TX7332_STATUS;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		if (cmd->addr >= get_tx_chip_count()) {
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);
		if (module_id == 0x00) {
			uartResp->data_len = (uint16_t)sizeof(tx_profile_cache[cmd->addr]);
			uartResp->data = (uint8_t *)&tx_profile_cache[cmd->addr];
		} else {
			process_i2c_forward(uartResp, cmd, module_id);
		}
		break;
	case OW_TX7332_RBLOCK:
		uartResp->command = OW_TX7332_RBLOCK;
		uartResp->addr = cmd->addr;
		uartResp->reserved = 0;
		uartResp->data_len = 0;
		uartResp->data = NULL;
		/* Request payload: uint16_t start_addr, uint8_t count, uint8_t reserved */
		if(cmd->data_len != 4 || cmd->addr >= get_tx_chip_count()){
			uartResp->packet_type = OW_ERROR;
			break;
		}

		module_id = ModuleManager_GetModuleIndex(cmd->addr);

		if(module_id == 0x00) // local
		{
			reg_address = cmd->data[0] | (cmd->data[1] << 8);
			reg_count   = cmd->data[2];
			if(reg_count == 0 || reg_count > REG_DATA_LEN){
				uartResp->packet_type = OW_ERROR;
				break;
			}

			memset(reg_data_buff, 0, REG_DATA_LEN * sizeof(uint32_t));
			for(int i = 0; i < reg_count; i++){
				reg_data_buff[i] = TX7332_ReadReg(&transmitters[cmd->addr], reg_address + i);
			}

			uartResp->data_len = (uint16_t)(reg_count * sizeof(uint32_t));
			uartResp->data = (uint8_t*)reg_data_buff;
		}else{
			process_i2c_forward(uartResp, cmd, module_id);
		}
		break;
	case OW_TX7332_DEVICE_COUNT:
	{
		static uint8_t temp_module_count;
		temp_module_count = get_module_count();
		uartResp->command = OW_TX7332_DEVICE_COUNT;
		uartResp->addr = 0;
		uartResp->reserved = 0;
		uartResp->data = &temp_module_count;
		uartResp->data_len = 1;
	}
		break;

#ifndef FDA_MODE  // refused in FDA_MODE (preset_policy.c), so not built into it
	case OW_TX7332_RESET:
		uartResp->command = OW_TX7332_RESET;
		uartResp->addr = 0;
		uartResp->reserved = 0;
		uartResp->data = NULL;
		uartResp->data_len = 0;
		break;
#endif
	default:
		uartResp->data_len = 0;
		uartResp->reserved = OW_INVALID_PACKET;
		uartResp->packet_type = OW_ERROR;
		break;
	}
}

#ifndef FDA_MODE
// Does this module run a raw write itself, rather than only forwarding it?
// TX7332 packets address a chip, the rest a module. SET_SWTRIG on module 0
// runs here and is also sent on to every other module, which unload there.
static bool raw_write_runs_here(const UartPacket *cmd)
{
	if (cmd->packet_type == OW_TX7332) return ModuleManager_GetModuleIndex(cmd->addr) == 0U;
	return cmd->addr == 0U;
}
#endif

// Checked before any handler or i2c forward. The clinical image (FDA_MODE)
// refuses whatever would change what its preset runs or what the device holds
// (preset_policy.c). A standard image lets a raw register, profile or trigger
// write through and leaves nothing loaded -- unless a loaded preset is
// running, which the write would change mid-burst.
// Returns OW_SUCCESS, or the code to refuse the command with.
static uint8_t preset_gate(const UartPacket *cmd)
{
#ifdef FDA_MODE
	// Raw I2C to a module bootloader: the bootloader's address before
	// enumeration, or the address of a module the master enumerated in its
	// bootloader (the SDK's secure slave update). Never a module's app.
	bool to_module_bootloader = false;
	if (cmd->packet_type == OW_I2C_PASSTHRU) {
		to_module_bootloader = (cmd->addr == MODULE_BL_DEFAULT_I2C_ADDR);
		for (uint8_t m = 1U; !to_module_bootloader && m < MAX_MODULES; m++) {
			const ModuleInfo *module = ModuleManager_GetModule(m);
			to_module_bootloader = module != NULL && module->mode == NODE_MODE_BOOTLOADER &&
			                       module->i2c_address == cmd->addr;
		}
	}
	return preset_policy_fda_refusal(cmd->packet_type, cmd->command, cmd->reserved, to_module_bootloader);
#else
	if (preset_policy_raw_write(cmd->packet_type, cmd->command) &&
	    !presets_raw_write(raw_write_runs_here(cmd))) {
		return OW_PRESET_BUSY;
	}
	return OW_SUCCESS;
#endif
}

bool process_if_command(UartPacket *cmd, UartPacket *resp)
{
	// I2C_TX_Packet i2c_packet;
	(void)print_uart_packet;

	resp->id = cmd->id;
	if(cmd->packet_type == OW_ONE_WIRE){
		resp->packet_type = OW_ONEWIRE_RESP;
	}else{
		resp->packet_type = OW_RESP;
	}
	resp->addr = 0;
	resp->reserved = 0;
	resp->data_len = 0;
	resp->data = 0;

	uint8_t refusal = preset_gate(cmd);
	if (refusal != OW_SUCCESS) {
		resp->command = cmd->command;
		resp->addr = cmd->addr;
		resp->reserved = refusal;
		resp->packet_type = OW_ERROR;
		return true;
	}

	switch (cmd->packet_type)
	{
	case OW_ONE_WIRE:
		ONE_WIRE_ProcessCommand(resp, cmd);
		break;
	case OW_CMD:
	case OW_CONTROLLER:
		//process by the USTX Controller
		CONTROLLER_ProcessCommand(resp, cmd);
		break;
	case OW_TX7332:
		TX7332_ProcessCommand(resp, cmd);
		break;
	case OW_I2C_PASSTHRU:
	{
		/* Raw I2C passthrough: forward bytes to an I2C slave (typically the
		 * DFU bootloader at 0x72) and optionally read back bytes.
		 *
		 * cmd->addr     = 7-bit I2C slave address
		 * cmd->command  = 0x00  write-only
		 *                 0x01  write then delay 5ms then read
		 * cmd->reserved = number of bytes to read back (command=0x01 only, max 255)
		 * cmd->data     = bytes to write (may be empty for a read-only op)
		 */
		static uint8_t i2c_passthru_rx[256];
		uint8_t i2c_addr = cmd->addr;
		uint8_t do_read  = (cmd->command == 0x01);
		uint8_t rx_count = cmd->reserved;

		resp->command   = cmd->command;
		resp->addr      = cmd->addr;
		resp->reserved  = 0;
		resp->data_len  = 0;
		resp->data      = NULL;

		/* Write phase (skip if no data) */
		if (cmd->data_len > 0) {
			if (send_buffer_to_slave_global(i2c_addr, cmd->data, cmd->data_len) != 0) {
				resp->packet_type = OW_ERROR;
				break;
			}
		}

		/* Optional read phase */
		if (do_read && rx_count > 0) {
			HAL_Delay(5); /* brief gap between write and read */
			memset(i2c_passthru_rx, 0, sizeof(i2c_passthru_rx));
			if (read_raw_from_slave_global(i2c_addr, i2c_passthru_rx, rx_count) != 0) {
				resp->packet_type = OW_ERROR;
				break;
			}
			resp->data_len = rx_count;
			resp->data     = i2c_passthru_rx;
		}
		break;
	}
	default:
		resp->data_len = 0;
		resp->reserved = OW_UNKNOWN_ERROR;
		resp->packet_type = OW_ERROR;
		break;
	}

	return true;

}
