/* ReactOS NVMe scsiport miniport (stornvme.sys).
 * LICENSE: GNU GPLv2. Register map: NVM Express Base Specification;
 * reference Linux drivers/nvme/host. */

#pragma once

#include <ntddk.h>
#include <srb.h>
#include <scsi.h>

#define NDEBUG
#include <debug.h>

/* ---- NVMe controller register offsets (BAR0) ---- */
#define NVME_REG_CAP_LO     0x00
#define NVME_REG_CAP_HI     0x04
#define NVME_REG_VS         0x08
#define NVME_REG_INTMS       0x0C
#define NVME_REG_INTMC       0x10
#define NVME_REG_CC         0x14
#define NVME_REG_CSTS       0x1C
#define NVME_REG_AQA        0x24
#define NVME_REG_ASQ_LO     0x28
#define NVME_REG_ASQ_HI     0x2C
#define NVME_REG_ACQ_LO     0x30
#define NVME_REG_ACQ_HI     0x34

/* CAP bits */
#define NVME_CAP_MQES_MASK  0xFFFFULL
#define NVME_CAP_CSS_NVM    (1ULL << 37)

/* CC bits */
#define NVME_CC_EN          0x00000001UL
#define NVME_CC_CSS_NVM     0x00000000UL
#define NVME_CC_MPS_SHIFT   7
#define NVME_CC_IOSQES_SHIFT 16
#define NVME_CC_IOCQES_SHIFT 20
#define NVME_CC_IOSQES_64   6UL
#define NVME_CC_IOCQES_16   4UL

/* CSTS bits */
#define NVME_CSTS_RDY       0x00000001UL
#define NVME_CSTS_CFS       0x00000002UL

/* Doorbell base + stride */
#define NVME_REG_DOORBELL   0x1000

/* Admin opcodes */
#define NVME_ADMIN_IDENTIFY 0x06

/* Admin queue geometry (1 page each) */
#define NVME_ADMIN_QDEPTH   64
#define NVME_SQE_SIZE       64
#define NVME_CQE_SIZE       16

/* PCI class for NVMe (mass storage / NVM) */
#define NVME_PCI_CLASS_BASE 0x01
#define NVME_PCI_CLASS_SUB  0x08

/* ---- Adapter extension (DeviceExtension) ---- */
typedef struct _NVME_ADAPTER_EXTENSION
{
    ULONG SystemIoBusNumber;
    ULONG SlotNumber;
    ULONG NextSlot;             /* PCI slot cursor for multi-adapter scan */
    ULONG NvmeBaseAddress;      /* BAR0 masked */
    PVOID RegBase;              /* mapped BAR0 */
    USHORT VendorID;
    USHORT DeviceID;
    UCHAR RevisionID;
    /* Volatile: GCC fuses adjacent plain ULONG stores into SSE movq and
       re-reads MMIO via movd — real hardware tolerates it, KVM raises
       "emulation failure" on vector-on-MMIO. */
    volatile ULONG CapLo;
    volatile ULONG CapHi;
    volatile ULONG Version;
    /* Admin queue (uncached DMA) */
    PVOID AdminSq;              /* 4K, 64 x 64B SQEs */
    PVOID AdminCq;              /* 4K, 64 x 16B CQEs (uses 1K) */
    PVOID IdentifyBuf;          /* 4K identify data */
    SCSI_PHYSICAL_ADDRESS AdminSqPhys;
    SCSI_PHYSICAL_ADDRESS AdminCqPhys;
    SCSI_PHYSICAL_ADDRESS IdentifyPhys;
    /* One IO queue pair + namespace identify buffer */
    PVOID IoSq;                 /* 4K */
    PVOID IoCq;                 /* 4K */
    PVOID NsBuf;                /* 4K */
    SCSI_PHYSICAL_ADDRESS IoSqPhys;
    SCSI_PHYSICAL_ADDRESS IoCqPhys;
    SCSI_PHYSICAL_ADDRESS NsPhys;
    /* Single-block read buffer + IO queue state */
    PVOID ReadBuf;              /* 4K */
    SCSI_PHYSICAL_ADDRESS ReadPhys;
    USHORT IoSqTail;
    USHORT IoCqHead;
    UCHAR IoCqPhase;
    /* Namespace size (from Identify NS) for READ_CAPACITY */
    ULONG NszeLo;
    ULONG NszeHi;
    ULONG DbStride;             /* 4 << CAP.DBS */
    USHORT SqTail;              /* next SQ slot */
    USHORT CqHead;              /* next CQ slot */
    UCHAR CqPhase;              /* expected phase bit */
    USHORT NextCid;             /* command identifier */
} NVME_ADAPTER_EXTENSION, *PNVME_ADAPTER_EXTENSION;

/* ---- Diagnostic checkpoints (bugcheck codes; payload noted per code) ---- */
#define NVME_GATE_N1_CAP    0x314D564EUL  /* '1MVN': (CapLo, VS, VendorID|DeviceID<<16) */
#define NVME_GATE_N2_IDENT  0x324D564EUL  /* '2MVN': (NN, VID, status, 0) */
#define NVME_GATE_N3_NS     0x334D564EUL  /* '3MVN': (NSZE-lo, NSZE-hi, status, nsid) */
#define NVME_GATE_N4_READ   0x344D564EUL  /* '4MVN': (dataDW0, dataDW1, status, 0) */
#define NVME_GATE_N4_STAGE  0x354D564EUL  /* '5MVN': (stage, status, 0, 0) debug */
#define NVME_GATE_N5_SRB    0x364D564EUL  /* '6MVN': (Function, opcode, P/T/L, xferLen) debug */
