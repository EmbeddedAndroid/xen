/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * Register rules for an Arm SMMUv2 that Xen does not drive and passes
 * through to a direct-mapped hardware domain, when the secure world owns
 * its top stream mapping groups and context banks (one of each per stream
 * the device tree marks "iommu-protected").
 *
 * The domain sees an SMMU without those groups and banks: the ID registers
 * count them out, their SMR, S2CR, CBAR, CBFRSYNRA and CBA2R read as zero
 * and ignore writes, and their bank pages abort. Its own groups cannot
 * catch a protected stream, its streams cannot translate through a kept
 * bank, its banks cannot take a kept bank's VMID or nest on it, and it
 * cannot turn the SMMU off (sCR0.CLIENTPD) or change the VMID width
 * (sCR0.VMID16EN). Every other register is the hardware's. The global
 * registers take 32-bit accesses only, so that no access spans a kept
 * register and the one next to it.
 */

#include "smmu-prot.h"

#define GR0_sCR0            0x000
#define GR0_ID0             0x020
#define GR0_ID1             0x024
#define GR0_SMR(n)          (0x800 + ((n) << 2))
#define GR0_S2CR(n)         (0xc00 + ((n) << 2))
#define GR1_CBA2R           0x800
#define GR1_CBA2R_END       0xc00

#define sCR0_CLIENTPD       (1U << 0)
#define sCR0_VMID16EN       (1U << 31)
#define CBAR_VMID_MASK      0xffU
#define CBA2R_VMID16_SHIFT  16
#define CBAR_TYPE_SHIFT     16
#define CBAR_TYPE_MASK      (3U << CBAR_TYPE_SHIFT)
#define CBAR_TYPE_NESTED    3U
#define CBAR_CBNDX_SHIFT    8
#define CBAR_CBNDX_MASK     0xffU
#define ID0_EXIDS           (1U << 8)
#define ID0_NUMSMRG_MASK    0xffU
#define ID1_PAGESIZE        (1U << 31)
#define ID1_NUMPAGENDXB(v)  (((v) >> 28) & 7U)
#define ID1_NUMS2CB_SHIFT   16
#define ID1_NUMS2CB_MASK    (0xffU << ID1_NUMS2CB_SHIFT)
#define ID1_NUMCB_MASK      0xffU
#define SMR_VALID           (1U << 31)
#define S2CR_CBNDX_MASK     0xffU
#define S2CR_TYPE_SHIFT     16
#define S2CR_TYPE_MASK      (3U << S2CR_TYPE_SHIFT)
#define S2CR_TYPE_TRANS     0U
#define S2CR_TYPE_FAULT     2U

bool smmu_prot_layout(struct smmu_prot_layout *l, uint32_t id0, uint32_t id1,
                      unsigned int nr_prot)
{
    l->pgshift = id1 & ID1_PAGESIZE ? 16 : 12;
    l->nr_pages = 1U << (ID1_NUMPAGENDXB(id1) + 1);
    l->nr_smr = id0 & ID0_NUMSMRG_MASK;
    l->nr_cb = id1 & ID1_NUMCB_MASK;
    l->exids = id0 & ID0_EXIDS;
    l->nr_prot = nr_prot;

    return l->nr_smr && l->nr_cb && l->nr_cb <= l->nr_pages;
}

static bool kept(unsigned int n, unsigned int nr, unsigned int nr_prot)
{
    return n < nr && n + nr_prot >= nr;
}

enum smmu_prot_op smmu_prot_classify(const struct smmu_prot_layout *l,
                                     unsigned long off, unsigned int bytes,
                                     bool write, unsigned int *idx)
{
    unsigned long page = off >> l->pgshift;
    unsigned long reg = off & ((1UL << l->pgshift) - 1);

    /*
     * With extended stream IDs the valid bits are in the S2CRs: not
     * handled, so the domain gets nothing rather than the secure streams.
     */
    if ( l->exids || l->nr_prot > l->nr_smr || l->nr_prot > l->nr_cb )
        return SMMU_PROT_ABORT;

    if ( page >= 2UL * l->nr_pages )
        return SMMU_PROT_ABORT;

    if ( page >= l->nr_pages )
        return kept(page - l->nr_pages, l->nr_cb, l->nr_prot)
               ? SMMU_PROT_ABORT : SMMU_PROT_MAP;

    if ( page > 1 )
        return SMMU_PROT_MAP;

    if ( (reg & 3) || bytes != 4 )
        return SMMU_PROT_HIDE;

    if ( page == 1 )
    {
        if ( reg >= GR1_CBA2R_END )
            return SMMU_PROT_HW;
        *idx = (reg & 0x3ff) >> 2;
        if ( kept(*idx, l->nr_cb, l->nr_prot) )
            return SMMU_PROT_HIDE;
        if ( !write )
            return SMMU_PROT_HW;
        if ( reg < 0x400 )
            return SMMU_PROT_CBAR;
        return reg >= GR1_CBA2R ? SMMU_PROT_CBA2R : SMMU_PROT_HW;
    }

    if ( reg >= GR0_SMR(0) && reg < GR0_SMR(l->nr_smr) )
    {
        *idx = (reg - GR0_SMR(0)) >> 2;
        return kept(*idx, l->nr_smr, l->nr_prot)
               ? SMMU_PROT_HIDE : SMMU_PROT_SMR;
    }
    if ( reg >= GR0_S2CR(0) && reg < GR0_S2CR(l->nr_smr) )
    {
        *idx = (reg - GR0_S2CR(0)) >> 2;
        return kept(*idx, l->nr_smr, l->nr_prot)
               ? SMMU_PROT_HIDE : SMMU_PROT_S2CR;
    }

    switch ( reg )
    {
    case GR0_sCR0:
        return write ? SMMU_PROT_SCR0 : SMMU_PROT_HW;
    case GR0_ID0:
        return write ? SMMU_PROT_HIDE : SMMU_PROT_ID0;
    case GR0_ID1:
        return write ? SMMU_PROT_HIDE : SMMU_PROT_ID1;
    }

    return SMMU_PROT_HW;
}

uint32_t smmu_prot_id0(const struct smmu_prot_layout *l, uint32_t hw)
{
    return (hw & ~ID0_NUMSMRG_MASK) | (l->nr_smr - l->nr_prot);
}

uint32_t smmu_prot_id1(const struct smmu_prot_layout *l, uint32_t hw)
{
    unsigned int nr_cb = l->nr_cb - l->nr_prot;
    unsigned int nr_s2 = (hw & ID1_NUMS2CB_MASK) >> ID1_NUMS2CB_SHIFT;

    if ( nr_s2 > nr_cb )
        nr_s2 = nr_cb;

    return (hw & ~(ID1_NUMS2CB_MASK | ID1_NUMCB_MASK)) |
           (nr_s2 << ID1_NUMS2CB_SHIFT) | nr_cb;
}

uint32_t smmu_prot_scr0(uint32_t val, uint32_t hw)
{
    return (val & ~(sCR0_CLIENTPD | sCR0_VMID16EN)) | (hw & sCR0_VMID16EN);
}

bool smmu_prot_vmid16(uint32_t scr0)
{
    return scr0 & sCR0_VMID16EN;
}

static bool vmid_ok(uint16_t vmid, const uint16_t *kept_vmids, unsigned int n)
{
    unsigned int i;

    /* VMID 0: the secure world has not programmed that bank yet */
    for ( i = 0; i < n; i++ )
        if ( kept_vmids[i] && vmid == kept_vmids[i] )
            return false;

    return true;
}

bool smmu_prot_cbar_ok(const struct smmu_prot_layout *l, uint32_t val,
                       const uint16_t *kept_vmids, unsigned int n,
                       bool vmid16)
{
    if ( ((val & CBAR_TYPE_MASK) >> CBAR_TYPE_SHIFT) == CBAR_TYPE_NESTED &&
         ((val >> CBAR_CBNDX_SHIFT) & CBAR_CBNDX_MASK) >=
         l->nr_cb - l->nr_prot )
        return false;

    return vmid16 || vmid_ok(val & CBAR_VMID_MASK, kept_vmids, n);
}

bool smmu_prot_cba2r_ok(uint32_t val, const uint16_t *kept_vmids,
                        unsigned int n, bool vmid16)
{
    return !vmid16 || vmid_ok(val >> CBA2R_VMID16_SHIFT, kept_vmids, n);
}

uint32_t smmu_prot_s2cr(const struct smmu_prot_layout *l, uint32_t val)
{
    if ( ((val & S2CR_TYPE_MASK) >> S2CR_TYPE_SHIFT) == S2CR_TYPE_TRANS &&
         (val & S2CR_CBNDX_MASK) >= l->nr_cb - l->nr_prot )
        return S2CR_TYPE_FAULT << S2CR_TYPE_SHIFT;

    return val;
}

uint32_t smmu_prot_smr(uint32_t smr, const uint32_t *streams, unsigned int n)
{
    unsigned int i;

    for ( i = 0; i < n && (smr & SMR_VALID); i++ )
    {
        uint32_t ignore = ((smr | streams[i]) >> 16) & 0x7fffU;

        if ( !((smr ^ streams[i]) & 0x7fffU & ~ignore) )
            smr &= ~SMR_VALID;
    }

    return smr;
}
