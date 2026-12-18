/* SPDX-License-Identifier: GPL-2.0-only */
/*
 * An Arm SMMUv2 that Xen does not drive is passed through to a
 * direct-mapped hardware domain (see handle_node()). When the device tree
 * marks some of its streams "iommu-protected", the secure world programs
 * them in the top groups and banks, which the domain must not reach. Xen
 * then traps the SMMU instead of mapping it: the global registers go
 * through the rules of smmu-prot.c, the domain's bank pages and the other
 * global pages are mapped on first access, and the kept banks abort.
 *
 * The layout is read from the ID registers at the domain's first access:
 * the domain only touches the SMMU with it powered and clocked, and Xen
 * must not read it otherwise.
 */

#include <xen/device_tree.h>
#include <xen/iocap.h>
#include <xen/iommu.h>
#include <xen/lib.h>
#include <xen/mm.h>
#include <xen/pfn.h>
#include <xen/sched.h>
#include <xen/spinlock.h>
#include <xen/vmap.h>
#include <xen/xmalloc.h>

#include <asm/io.h>
#include <asm/mmio.h>
#include <asm/p2m.h>

#include "smmu-prot.h"

struct smmu_pt {
    paddr_t phys;
    void __iomem *base;
    spinlock_t lock;
    bool ready;
    struct smmu_prot_layout l;
    unsigned int nr_streams;
    uint32_t streams[SMMU_PROT_MAX_STREAMS];
};

/* Whether the layout is known; read from the ID registers at the first access */
static bool smmu_pt_ready(struct smmu_pt *p)
{
    if ( ACCESS_ONCE(p->ready) )
    {
        smp_rmb();
        return true;
    }

    spin_lock(&p->lock);
    if ( !p->ready &&
         smmu_prot_layout(&p->l, readl_relaxed(p->base + 0x20),
                          readl_relaxed(p->base + 0x24), p->nr_streams) )
    {
        smp_wmb();
        p->ready = true;
    }
    spin_unlock(&p->lock);

    return p->ready;
}

/*
 * The VMID of each kept bank, which the domain's banks may not take: from
 * CBA2R when the SMMU uses 16-bit VMIDs, else from CBAR.
 */
static unsigned int smmu_pt_kept_vmids(struct smmu_pt *p, uint16_t *vmids,
                                       bool vmid16)
{
    unsigned int i, first = p->l.nr_cb - p->l.nr_prot;
    unsigned long gr1 = 1UL << p->l.pgshift;
    uint32_t v;

    for ( i = 0; i < p->l.nr_prot; i++ )
    {
        v = readl_relaxed(p->base + gr1 + (vmid16 ? 0x800 : 0) +
                          ((first + i) << 2));
        vmids[i] = vmid16 ? v >> 16 : v & 0xff;
    }

    return p->l.nr_prot;
}

static int smmu_pt_map(struct domain *d, struct smmu_pt *p, unsigned long off)
{
    paddr_t pa = p->phys + (off & ~((1UL << p->l.pgshift) - 1));

    return map_mmio_regions(d, gaddr_to_gfn(pa),
                            1UL << (p->l.pgshift - PAGE_SHIFT),
                            maddr_to_mfn(pa));
}

static register_t smmu_pt_hw_read(void __iomem *a, enum dabt_size size)
{
    switch ( size )
    {
    case DABT_BYTE:
        return readb_relaxed(a);
    case DABT_HALF_WORD:
        return readw_relaxed(a);
    case DABT_WORD:
        return readl_relaxed(a);
    default:
#ifdef CONFIG_ARM_64
        return readq_relaxed(a);
#else
        /* An AArch32 access with a valid syndrome is at most a word */
        ASSERT_UNREACHABLE();
        return 0;
#endif
    }
}

static void smmu_pt_hw_write(void __iomem *a, enum dabt_size size,
                             register_t r)
{
    switch ( size )
    {
    case DABT_BYTE:
        writeb_relaxed(r, a);
        break;
    case DABT_HALF_WORD:
        writew_relaxed(r, a);
        break;
    case DABT_WORD:
        writel_relaxed(r, a);
        break;
    default:
#ifdef CONFIG_ARM_64
        writeq_relaxed(r, a);
#else
        ASSERT_UNREACHABLE();
#endif
        break;
    }
}

static int smmu_pt_read(struct vcpu *v, mmio_info_t *info, register_t *r,
                        void *priv)
{
    struct smmu_pt *p = priv;
    unsigned long off = info->gpa - p->phys;
    void __iomem *a = p->base + off;
    unsigned int idx = 0;

    if ( !smmu_pt_ready(p) )
        return 0;

    *r = 0;
    switch ( smmu_prot_classify(&p->l, off, 1U << info->dabt.size, false,
                                &idx) )
    {
    case SMMU_PROT_ABORT:
        return 0;
    case SMMU_PROT_HIDE:
        break;
    case SMMU_PROT_ID0:
        *r = smmu_prot_id0(&p->l, readl_relaxed(a));
        break;
    case SMMU_PROT_ID1:
        *r = smmu_prot_id1(&p->l, readl_relaxed(a));
        break;
    case SMMU_PROT_MAP:
        if ( smmu_pt_map(v->domain, p, off) )
            return 0;
        fallthrough;
    default:
        *r = smmu_pt_hw_read(a, info->dabt.size);
        break;
    }

    return 1;
}

static int smmu_pt_write(struct vcpu *v, mmio_info_t *info, register_t r,
                         void *priv)
{
    struct smmu_pt *p = priv;
    unsigned long off = info->gpa - p->phys;
    void __iomem *a = p->base + off;
    unsigned int idx = 0, n;
    uint16_t vmids[SMMU_PROT_MAX_STREAMS];
    enum smmu_prot_op op;
    bool vmid16, ok;

    if ( !smmu_pt_ready(p) )
        return 0;

    op = smmu_prot_classify(&p->l, off, 1U << info->dabt.size, true, &idx);
    switch ( op )
    {
    case SMMU_PROT_ABORT:
        return 0;
    case SMMU_PROT_HIDE:
    case SMMU_PROT_ID0:
    case SMMU_PROT_ID1:
        break;
    case SMMU_PROT_SCR0:
        writel_relaxed(smmu_prot_scr0(r, readl_relaxed(a)), a);
        break;
    case SMMU_PROT_CBAR:
    case SMMU_PROT_CBA2R:
        vmid16 = smmu_prot_vmid16(readl_relaxed(p->base));
        n = smmu_pt_kept_vmids(p, vmids, vmid16);
        ok = op == SMMU_PROT_CBAR
             ? smmu_prot_cbar_ok(&p->l, r, vmids, n, vmid16)
             : smmu_prot_cba2r_ok(r, vmids, n, vmid16);
        if ( ok )
            writel_relaxed(r, a);
        else
            gprintk(XENLOG_WARNING, "SMMU %#"PRIpaddr": %s %u = %#x would alias a kept bank, dropped\n",
                    p->phys, op == SMMU_PROT_CBAR ? "CBAR" : "CBA2R", idx,
                    (uint32_t)r);
        break;
    case SMMU_PROT_SMR:
        /* It reads back what is in effect */
        writel_relaxed(smmu_prot_smr(r, p->streams, p->nr_streams), a);
        break;
    case SMMU_PROT_S2CR:
        writel_relaxed(smmu_prot_s2cr(&p->l, r), a);
        break;
    case SMMU_PROT_MAP:
        if ( smmu_pt_map(v->domain, p, off) )
            return 0;
        fallthrough;
    default:
        smmu_pt_hw_write(a, info->dabt.size, r);
        break;
    }

    return 1;
}

static const struct mmio_handler_ops smmu_pt_ops = {
    .read = smmu_pt_read,
    .write = smmu_pt_write,
};

/* The secure streams of @smmu as SMR values; > SMMU_PROT_MAX_STREAMS: too many */
static unsigned int __init smmu_pt_streams(const struct dt_device_node *smmu,
                                           uint32_t *s)
{
    struct dt_device_node *np;
    unsigned int n = 0;

    dt_for_each_device_node ( dt_host, np )
    {
        struct dt_phandle_args args, extra;

        if ( !dt_property_read_bool(np, "iommu-protected") ||
             dt_parse_phandle_with_args(np, "iommus", "#iommu-cells", 0,
                                        &args) ||
             args.np != smmu )
            continue;

        /* The binding allows one "iommus" entry, the protected stream */
        if ( args.args_count < 1 ||
             !dt_parse_phandle_with_args(np, "iommus", "#iommu-cells", 1,
                                         &extra) )
            return SMMU_PROT_MAX_STREAMS + 1;

        if ( n < SMMU_PROT_MAX_STREAMS )
            s[n] = (args.args_count > 1 ? args.args[1] << 16 : 0) |
                   (args.args[0] & 0xffffU);
        n++;
    }

    return n;
}

int __init iommu_dt_hwdom_protect(struct domain *d,
                                  const struct dt_device_node *np)
{
    struct smmu_pt *p;
    paddr_t addr, size;
    unsigned int n;
    int rc;

    if ( !is_hardware_domain(d) || !is_domain_direct_mapped(d) ||
         dt_device_is_compatible(np, "arm,smmu-v3") )
        return 0;

    p = xzalloc(struct smmu_pt);
    if ( !p )
        return -ENOMEM;

    n = smmu_pt_streams(np, p->streams);
    if ( !n )
    {
        xfree(p);
        return 0;
    }
    if ( n > SMMU_PROT_MAX_STREAMS )
    {
        printk(XENLOG_ERR "%s: %u secure streams or a malformed one, at most %u handled\n",
               dt_node_full_name(np), n, SMMU_PROT_MAX_STREAMS);
        xfree(p);
        return -E2BIG;
    }

    rc = dt_device_get_paddr(np, 0, &addr, &size);
    if ( rc )
        goto err;

    p->phys = addr;
    p->nr_streams = n;
    spin_lock_init(&p->lock);
    p->base = ioremap_nocache(addr, size);
    rc = -ENOMEM;
    if ( !p->base )
        goto err;

    /* The domain maps the SMMU only through the handler below */
    rc = iomem_deny_access(d, paddr_to_pfn(addr),
                           paddr_to_pfn(addr + size - 1));
    if ( !rc )
        rc = unmap_mmio_regions(d, gaddr_to_gfn(addr), PFN_UP(size),
                                maddr_to_mfn(addr));
    if ( rc )
        goto err_unmap;

    register_mmio_handler(d, &smmu_pt_ops, addr, size, p);

    printk(XENLOG_INFO "%s: %pd gets it without the top %u group(s) and bank(s) of the secure world\n",
           dt_node_full_name(np), d, n);

    return n;

 err_unmap:
    iounmap(p->base);
 err:
    xfree(p);
    return rc;
}
