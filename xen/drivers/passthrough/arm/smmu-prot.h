/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Register rules for an Arm SMMUv2 that Xen does not drive and passes
 * through to a direct-mapped hardware domain, when the secure world owns
 * its top stream mapping groups and context banks.
 */
#ifndef __ARM_SMMU_PROT_H__
#define __ARM_SMMU_PROT_H__

#include <xen/types.h>

#define SMMU_PROT_MAX_STREAMS   8

struct smmu_prot_layout {
    unsigned int pgshift;       /* register page size */
    unsigned int nr_pages;      /* pages in each half: global, banks */
    unsigned int nr_smr;        /* as the hardware has them */
    unsigned int nr_cb;
    unsigned int nr_prot;       /* top groups and banks kept back */
    bool exids;
};

/* What to do with a hardware domain access at an offset of the SMMU */
enum smmu_prot_op {
    SMMU_PROT_HW,       /* to the register as is */
    SMMU_PROT_MAP,      /* a page the domain may map directly */
    SMMU_PROT_HIDE,     /* reads as zero, writes ignored */
    SMMU_PROT_ABORT,    /* data abort to the domain */
    SMMU_PROT_ID0,      /* counts without the kept groups */
    SMMU_PROT_ID1,      /* counts without the kept banks */
    SMMU_PROT_SCR0,     /* a write that may not bypass the SMMU */
    SMMU_PROT_SMR,      /* idx = group */
    SMMU_PROT_S2CR,     /* idx = group */
    SMMU_PROT_CBAR,     /* idx = bank; a write must not alias a kept bank */
    SMMU_PROT_CBA2R,    /* idx = bank; a write must not alias a kept bank */
};

/* False when the ID registers do not describe an SMMU (read unpowered) */
bool smmu_prot_layout(struct smmu_prot_layout *l, uint32_t id0, uint32_t id1,
                      unsigned int nr_prot);
/* @bytes: access size; the global registers take 32-bit accesses only */
enum smmu_prot_op smmu_prot_classify(const struct smmu_prot_layout *l,
                                     unsigned long off, unsigned int bytes,
                                     bool write, unsigned int *idx);

uint32_t smmu_prot_id0(const struct smmu_prot_layout *l, uint32_t hw);
uint32_t smmu_prot_id1(const struct smmu_prot_layout *l, uint32_t hw);
/* @hw: sCR0 as it is; VMID16EN stays as it is, CLIENTPD stays clear */
uint32_t smmu_prot_scr0(uint32_t val, uint32_t hw);
/* Whether the banks take their VMID from CBA2R (16-bit) rather than CBAR */
bool smmu_prot_vmid16(uint32_t scr0);
/*
 * Whether CBAR value @val may be written: not nested on a kept bank and,
 * with 8-bit VMIDs (@vmid16 false), no VMID of a programmed kept bank
 * (@kept_vmids, @n of them; 0 is a bank the secure world has not
 * programmed yet).
 */
bool smmu_prot_cbar_ok(const struct smmu_prot_layout *l, uint32_t val,
                       const uint16_t *kept_vmids, unsigned int n,
                       bool vmid16);
/* Whether CBA2R value @val may be written: the same VMID rule, 16-bit */
bool smmu_prot_cba2r_ok(uint32_t val, const uint16_t *kept_vmids,
                        unsigned int n, bool vmid16);
uint32_t smmu_prot_s2cr(const struct smmu_prot_layout *l, uint32_t val);
/* @smr with VALID cleared if it can match one of @streams (mask << 16 | id) */
uint32_t smmu_prot_smr(uint32_t smr, const uint32_t *streams, unsigned int n);

#endif /* __ARM_SMMU_PROT_H__ */
