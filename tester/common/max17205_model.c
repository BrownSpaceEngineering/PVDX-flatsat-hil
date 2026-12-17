/**
 * max17205_model.c
 *
 * MAX17205 fuel gauges (datasheet MAX17201-MAX17215, PVDXdevref markdown/fuel-gauge), one per battery pack. Each is a
 * file of 16-bit registers: 0x36 addresses 0x000-0x0FF and 0x0B addresses 0x100-0x1FF, the first byte of a write
 * sets the address within that page, and words go LSB first, the address advancing after each word. The host sets the
 * registers the flatsat reads (fg set), already encoded: the conversions depend on the flatsat's sense resistor, which
 * hil/lib/models.py reads from the flatsat's sources. Writes are stored and counted. The flatsat configures each gauge in
 * shadow RAM (0x180-0x1DF), which the part applies at a fuel gauge reset (Config2.POR_CMD), as modelled here. It must
 * never write the nonvolatile memory (Copy NV Block, or an NV lock: a few writes in the part's life), so those commands
 * are counted separately. Registers start at the part's factory defaults (datasheet Table 22).
 */

#include "max17205_model.h"

#include <string.h>

#include "cmd.h"
#include "tester_platform.h"

#define REG_STATUS 0x000u
#define REG_REPSOC 0x006u
#define REG_TEMP 0x008u
#define REG_VCELL 0x009u
#define REG_CURRENT 0x00Au
#define REG_FULLSOCTHR 0x013u
#define REG_DESIGNCAP 0x018u
#define REG_ICHGTERM 0x01Eu
#define REG_DEVNAME 0x021u
#define REG_FULLCAPNOM 0x023u
#define REG_VEMPTY 0x03Au
#define REG_COMMAND 0x060u
#define REG_CONFIG2 0x0BBu
#define REG_PACKCFG 0x0BDu
#define REG_CELL2 0x0D7u
#define REG_CELL1 0x0D8u
#define REG_BATT 0x0DAu
#define REG_NICHGTERM 0x19Cu
#define REG_NVEMPTY 0x19Eu
#define REG_NFULLCAPNOM 0x1A5u
#define REG_NDESIGNCAP 0x1B3u
#define REG_NPACKCFG 0x1B5u
#define REG_NNVCFG0 0x1B8u
#define REG_NNVCFG1 0x1B9u
#define REG_NFULLSOCTHR 0x1C6u
#define REG_NRSENSE 0x1CFu

#define STATUS_POR 0x0002u
#define CONFIG2_POR_CMD 0x0001u   // Fuel gauge reset: applies shadow RAM
#define COMMAND_COPY_NV 0xE904u   // Copy NV Block
#define COMMAND_NV_LOCK 0x6A00u   // NV Lock (low byte: what to lock)
#define NVCFG0_ENDC 0x0010u       // Restore DesignCap from nDesignCap
#define NVCFG0_ENVE 0x0020u       // Restore VEmpty from nVEmpty
#define NVCFG0_ENICT 0x0080u      // Restore IChgTerm from nIChgTerm
#define NVCFG1_ENFTH 0x2000u      // Restore FullSOCThr from nFullSOCThr
#define DEVNAME_MAX17205 0x4005u  // Device 5h (MAX17205/15), revision 4
// Factory defaults (datasheet Table 22) and what the active registers take from them
#define PACKCFG_FACTORY 0x0A02u   // NCELLS = 2, VBATT, die temperature
#define NFULLCAPNOM_FACTORY 0x0BB8u
#define NNVCFG0_FACTORY 0x0100u
#define NNVCFG1_FACTORY 0x0006u
#define NRSENSE_FACTORY 0x03E8u   // 10 mOhm
#define VEMPTY_DEFAULT 0xA561u    // 3.3 V empty, 3.88 V recovery
#define FULLSOCTHR_DEFAULT 0x5005u
#define CELL_3V7 0xB900u      // 3.7 V at 78.125 uV/LSB
#define BATT_7V4 0x1720u      // 7.4 V at 1.25 mV/LSB
#define REPSOC_50_PCT 0x3200u // 1/256 % per LSB
#define TEMP_20_C 0x1400u     // 1/256 degC per LSB

typedef struct {
    max17205_fault_t fault;
    uint16_t regs[MAX17205_REG_COUNT];
    uint16_t pointer;  // Register the next word goes to or comes from
    bool pointer_set;  // The first byte of a write is the register address
    bool high_byte;    // The next byte is the current word's MSB
    uint8_t low_byte;  // LSB of a word being written
    // Statistics
    uint32_t transactions;
    uint32_t nacks;
    uint32_t words_read;
    uint32_t words_written;
    uint32_t nv_writes;  // Copy NV Block and NV Lock commands
    uint32_t fg_resets;  // Fuel gauge resets
} gauge_t;

static gauge_t gauges[MAX17205_PACKS];

static void power_on(gauge_t *g) {
    const max17205_fault_t fault = g->fault;
    memset(g, 0, sizeof(*g));
    g->fault = fault;
    g->regs[REG_STATUS] = STATUS_POR;
    g->regs[REG_REPSOC] = REPSOC_50_PCT;
    g->regs[REG_TEMP] = TEMP_20_C;
    g->regs[REG_VCELL] = CELL_3V7;
    g->regs[REG_CELL1] = CELL_3V7;
    g->regs[REG_CELL2] = CELL_3V7;
    g->regs[REG_BATT] = BATT_7V4;
    g->regs[REG_DEVNAME] = DEVNAME_MAX17205;
    // Shadow RAM as it comes from the factory; nDesignCap, nIChgTerm, nVEmpty and nFullSOCThr are 0
    g->regs[REG_NPACKCFG] = PACKCFG_FACTORY;
    g->regs[REG_NFULLCAPNOM] = NFULLCAPNOM_FACTORY;
    g->regs[REG_NNVCFG0] = NNVCFG0_FACTORY;
    g->regs[REG_NNVCFG1] = NNVCFG1_FACTORY;
    g->regs[REG_NRSENSE] = NRSENSE_FACTORY;
    // The active registers they give with no restore enabled: DesignCap = FullCapRep, IChgTerm = FullCapRep / 3
    g->regs[REG_PACKCFG] = PACKCFG_FACTORY;
    g->regs[REG_FULLCAPNOM] = NFULLCAPNOM_FACTORY;
    g->regs[REG_DESIGNCAP] = NFULLCAPNOM_FACTORY;
    g->regs[REG_ICHGTERM] = (uint16_t)(NFULLCAPNOM_FACTORY / 3u);
    g->regs[REG_VEMPTY] = VEMPTY_DEFAULT;
    g->regs[REG_FULLSOCTHR] = FULLSOCTHR_DEFAULT;
}

// A fuel gauge reset: the part restarts with its shadow RAM settings (datasheet Table 22, "Reset Commands")
static void fuel_gauge_reset(gauge_t *g) {
    uint16_t *const r = g->regs;
    r[REG_PACKCFG] = r[REG_NPACKCFG];
    r[REG_FULLCAPNOM] = r[REG_NFULLCAPNOM];
    r[REG_DESIGNCAP] = (r[REG_NNVCFG0] & NVCFG0_ENDC) ? r[REG_NDESIGNCAP] : r[REG_NFULLCAPNOM];
    r[REG_VEMPTY] = (r[REG_NNVCFG0] & NVCFG0_ENVE) ? r[REG_NVEMPTY] : VEMPTY_DEFAULT;
    r[REG_ICHGTERM] = (r[REG_NNVCFG0] & NVCFG0_ENICT) ? r[REG_NICHGTERM] : (uint16_t)(r[REG_NFULLCAPNOM] / 3u);
    r[REG_FULLSOCTHR] = (r[REG_NNVCFG1] & NVCFG1_ENFTH) ? r[REG_NFULLSOCTHR] : FULLSOCTHR_DEFAULT;
    r[REG_STATUS] |= STATUS_POR;
    r[REG_CONFIG2] &= (uint16_t)~CONFIG2_POR_CMD; // The bit clears itself after the restart
    g->fg_resets++;
}

// What a word written to a register does besides being stored
static void written(gauge_t *g, uint16_t reg, uint16_t word) {
    if (reg == REG_CONFIG2 && (word & CONFIG2_POR_CMD)) {
        fuel_gauge_reset(g);
    } else if (reg == REG_COMMAND && (word == COMMAND_COPY_NV || (word & 0xFF00u) == COMMAND_NV_LOCK)) {
        g->nv_writes++;
    }
}

static void advance(gauge_t *g) {
    g->pointer = (uint16_t)((g->pointer + 1u) % MAX17205_REG_COUNT);
}

/* ---------- I2C CALLBACKS (from the bus interrupts) ---------- */

bool max17205_start(uint8_t pack, uint8_t addr, bool read) {
    gauge_t *const g = &gauges[pack];
    if (g->fault == MAX17205_FAULT_NACK) {
        g->nacks++;
        return false;
    }
    g->transactions++;
    g->high_byte = false;
    g->pointer_set = read; // A read continues from the current pointer
    if (!read) {
        g->pointer = addr == MAX17205_ADDR_HIGH ? 0x100u : 0x000u; // The page; the first byte gives the rest
    }
    return true;
}

void max17205_write(uint8_t pack, uint8_t byte) {
    gauge_t *const g = &gauges[pack];
    if (!g->pointer_set) {
        g->pointer = (uint16_t)(g->pointer | byte);
        g->pointer_set = true;
        return;
    }
    if (!g->high_byte) {
        g->low_byte = byte;
        g->high_byte = true;
        return;
    }
    const uint16_t word = (uint16_t)(g->low_byte | (byte << 8));
    g->regs[g->pointer] = word;
    g->words_written++;
    g->high_byte = false;
    written(g, g->pointer, word);
    advance(g);
}

uint8_t max17205_read(uint8_t pack) {
    gauge_t *const g = &gauges[pack];
    const uint16_t word = g->regs[g->pointer];
    if (!g->high_byte) {
        g->high_byte = true;
        return (uint8_t)word;
    }
    g->high_byte = false;
    g->words_read++;
    advance(g);
    return (uint8_t)(word >> 8);
}

void max17205_end(uint8_t pack) {
    gauges[pack].high_byte = false; // A half-written word is dropped
}

/* ---------- PUBLIC ---------- */

void max17205_reset(void) {
    const uint32_t state = platform_irq_save();
    for (uint8_t p = 0; p < MAX17205_PACKS; p++) {
        power_on(&gauges[p]);
    }
    platform_irq_restore(state);
}

bool max17205_set_reg(uint8_t pack, uint16_t reg, uint16_t value) {
    if (pack >= MAX17205_PACKS || reg >= MAX17205_REG_COUNT) {
        return false;
    }
    gauges[pack].regs[reg] = value; // One aligned halfword store, so the interrupt never sees half of it
    return true;
}

void max17205_set_fault(uint8_t pack, max17205_fault_t fault) {
    if (pack >= MAX17205_PACKS) {
        return;
    }
    gauges[pack].fault = fault;
    platform_hold_fg_bus(pack, fault == MAX17205_FAULT_HOLD_BUS);
}

int max17205_json(char *buf, size_t len) {
    int n = cmd_append(buf, len, 0, "\"packs\":[");
    for (uint8_t p = 0; p < MAX17205_PACKS; p++) {
        const uint32_t state = platform_irq_save();
        const gauge_t *const g = &gauges[p];
        const uint32_t counts[6] = {g->transactions, g->nacks, g->words_read, g->words_written, g->nv_writes, g->fg_resets};
        const uint16_t regs[5] = {g->regs[REG_STATUS], g->regs[REG_REPSOC], g->regs[REG_BATT], g->regs[REG_CURRENT],
                                  g->regs[REG_TEMP]};
        const max17205_fault_t fault = g->fault;
        platform_irq_restore(state);
        n = cmd_append(buf, len, n,
                       "%s{\"fault\":%d,\"transactions\":%lu,\"nacks\":%lu,\"words_read\":%lu,\"words_written\":%lu,"
                       "\"nv_writes\":%lu,\"fg_resets\":%lu,"
                       "\"status\":%u,\"repsoc\":%u,\"batt\":%u,\"current\":%u,\"temp\":%u}",
                       p ? "," : "", (int)fault, (unsigned long)counts[0], (unsigned long)counts[1], (unsigned long)counts[2],
                       (unsigned long)counts[3], (unsigned long)counts[4], (unsigned long)counts[5], regs[0], regs[1], regs[2],
                       regs[3], regs[4]);
    }
    return cmd_append(buf, len, n, "]");
}
