/* ReactOS NVMe scsiport miniport (stornvme.sys): PCI scan, BAR0 mapping,
 * controller init, admin/IO queues, SCSI INQUIRY/READ_CAPACITY/READ/WRITE.
 * LICENSE: GNU GPLv2. Spec details in drivers/storage-nvme/NOTES.md. */

#include "stornvme.h"

/* Submit one admin command on queue 0 and poll for its completion.
 * sqe10/sqe11 = CDW10/CDW11, prp = PRP1 (64-bit). Returns FALSE on timeout. */
static BOOLEAN
NvmeAdminCmd(
    __in PNVME_ADAPTER_EXTENSION adapterExtension,
    __in PUCHAR db,
    __in ULONG opcode,
    __in ULONG nsid,
    __in ULONG cdw10,
    __in ULONG cdw11,
    __in ULONG prpLo,
    __in ULONG prpHi,
    __out PULONG status)
{
    PULONG sqe;
    USHORT cid;
    ULONG i;

    *status = 0xFFFFFFFFUL;
    cid = adapterExtension->NextCid++;
    sqe = (PULONG)((PUCHAR)adapterExtension->AdminSq + adapterExtension->SqTail * NVME_SQE_SIZE);
    RtlZeroMemory(sqe, NVME_SQE_SIZE);
    sqe[0] = ((ULONG)cid << 16) | opcode; /* CDW0: CID + opcode */
    sqe[1] = nsid;
    sqe[6] = prpLo;                       /* PRP1 lo */
    sqe[7] = prpHi;                       /* PRP1 hi */
    sqe[10] = cdw10;
    sqe[11] = cdw11;
    adapterExtension->SqTail = (adapterExtension->SqTail + 1) % NVME_ADMIN_QDEPTH;
    ScsiPortWriteRegisterUlong((PULONG)(db + 0 * adapterExtension->DbStride),
        adapterExtension->SqTail); /* SQ0 tail doorbell */

    for (i = 0; i < 5000; i++)
    {
        PUCHAR cqe = (PUCHAR)adapterExtension->AdminCq + adapterExtension->CqHead * NVME_CQE_SIZE;
        ULONG cqeDw3 = *(PULONG)(cqe + 12);  /* DW3: CID[15:0] | status[31:16] (bit16=phase) */
        USHORT cqeCid = (USHORT)(cqeDw3 & 0xFFFF);
        USHORT cqeStatus = (USHORT)((cqeDw3 >> 16) & 0xFFFF);
        if (cqeCid == cid && ((cqeStatus & 0x1) == adapterExtension->CqPhase))
        {
            *status = (cqeStatus >> 1) & 0x7FFF; /* SCT|SC|DNR */
            adapterExtension->CqHead = (adapterExtension->CqHead + 1) % NVME_ADMIN_QDEPTH;
            if (adapterExtension->CqHead == 0)
                adapterExtension->CqPhase ^= 1;
            ScsiPortWriteRegisterUlong((PULONG)(db + 1 * adapterExtension->DbStride), adapterExtension->CqHead);
            return TRUE;
        }
        ScsiPortStallExecution(1000);
    }
    return FALSE;
}

#define NVME_ADMIN_SET_FEATURES 0x09
#define NVME_ADMIN_CREATE_CQ    0x05
#define NVME_ADMIN_CREATE_SQ    0x01  /* NB: 0x04 is DELETE CQ, not CREATE SQ */
#define NVME_ADMIN_DELETE_CQ    0x04
#define NVME_FEAT_NUM_QUEUES    0x07
#define NVME_IO_QDEPTH          64
#define NVME_IO_QID             1
/* Create-queue CDW10 layout: QID in LO16, QSIZE in HI16
   (e.g. 0x005A003F creates CQ 63 with qsize 90; SeaBIOS uses the same
   layout; CDW11 holds CQID in HI16). The (QID<<16)|QSIZE order is wrong. */
#define NVME_IO_READ            0x02
#define NVME_IO_WRITE           0x01

/* Submit one IO command on queue 1 and poll IO CQ1.
 * blocks = block count (NLB field = blocks-1). */
static BOOLEAN
NvmeIoCmd(
    __in PNVME_ADAPTER_EXTENSION adapterExtension,
    __in PUCHAR db,
    __in ULONG opcode,
    __in ULONG nsid,
    __in ULONG lbaLo,
    __in ULONG lbaHi,
    __in USHORT blocks,
    __in ULONG prpLo,
    __in ULONG prpHi,
    __out PULONG status)
{
    PULONG sqe;
    USHORT cid;
    ULONG i;
    ULONG sqOff, cqOff;

    *status = 0xFFFFFFFFUL;
    cid = adapterExtension->NextCid++;
    sqe = (PULONG)((PUCHAR)adapterExtension->IoSq + adapterExtension->IoSqTail * NVME_SQE_SIZE);
    RtlZeroMemory(sqe, NVME_SQE_SIZE);
    sqe[0] = ((ULONG)cid << 16) | opcode;
    sqe[1] = nsid;
    sqe[6] = prpLo;
    sqe[7] = prpHi;
    sqe[10] = lbaLo;                        /* CDW10: SLBA lo */
    sqe[11] = lbaHi;                        /* CDW11: SLBA hi */
    sqe[12] = (ULONG)(blocks - 1);          /* CDW12: NLB (0-based) */
    adapterExtension->IoSqTail = (adapterExtension->IoSqTail + 1) % NVME_IO_QDEPTH;
    sqOff = 2 * NVME_IO_QID * adapterExtension->DbStride;
    cqOff = (2 * NVME_IO_QID + 1) * adapterExtension->DbStride;
    ScsiPortWriteRegisterUlong((PULONG)(db + sqOff),
        adapterExtension->IoSqTail); /* SQ1 tail doorbell */

    for (i = 0; i < 5000; i++)
    {
        PUCHAR cqe = (PUCHAR)adapterExtension->IoCq + adapterExtension->IoCqHead * NVME_CQE_SIZE;
        ULONG cqeDw3 = *(PULONG)(cqe + 12);
        USHORT cqeCid = (USHORT)(cqeDw3 & 0xFFFF);
        USHORT cqeStatus = (USHORT)((cqeDw3 >> 16) & 0xFFFF);
        if (cqeCid == cid && ((cqeStatus & 0x1) == adapterExtension->IoCqPhase))
        {
            *status = (cqeStatus >> 1) & 0x7FFF;
            adapterExtension->IoCqHead = (adapterExtension->IoCqHead + 1) % NVME_IO_QDEPTH;
            if (adapterExtension->IoCqHead == 0)
                adapterExtension->IoCqPhase ^= 1;
            ScsiPortWriteRegisterUlong((PULONG)(db + cqOff),
                adapterExtension->IoCqHead);
            return TRUE;
        }
        ScsiPortStallExecution(1000);
    }
    return FALSE;
}

BOOLEAN
NTAPI
NvmeHwInitialize(
    __in PVOID DeviceExtension)
{
    PNVME_ADAPTER_EXTENSION adapterExtension = (PNVME_ADAPTER_EXTENSION)DeviceExtension;
    PUCHAR regs = (PUCHAR)adapterExtension->RegBase;
    ULONG cc, csts, i, toMs;
    PUCHAR db;
    ULONG nn, vid, status;
    ULONG nszeLo, nszeHi;

    if (regs == NULL || adapterExtension->AdminSq == NULL)
        return FALSE;

    DbgPrint("STORNVME: init: disable CC\n");
    db = regs + NVME_REG_DOORBELL;

    /* 1. Disable controller, wait for RDY=0 */
    cc = ScsiPortReadRegisterUlong((PULONG)(regs + NVME_REG_CC));
    cc &= ~NVME_CC_EN;
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_CC), cc);
    toMs = (((adapterExtension->CapHi >> 24) & 0xFF) + 2) * 500;
    for (i = 0; i < toMs; i++)
    {
        csts = ScsiPortReadRegisterUlong((PULONG)(regs + NVME_REG_CSTS));
        if ((csts & NVME_CSTS_RDY) == 0)
            break;
        ScsiPortStallExecution(1000);
    }
    if (csts & NVME_CSTS_RDY)
        return FALSE;

    DbgPrint("STORNVME: init: RDY0 clear\n");
    /* 2. Program admin queues: AQA (63/63), ASQ, ACQ */
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_AQA),
        ((ULONG)(NVME_ADMIN_QDEPTH - 1) << 16) | (NVME_ADMIN_QDEPTH - 1));
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_ASQ_LO),
        adapterExtension->AdminSqPhys.LowPart);
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_ASQ_HI),
        (ULONG)adapterExtension->AdminSqPhys.HighPart);
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_ACQ_LO),
        adapterExtension->AdminCqPhys.LowPart);
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_ACQ_HI),
        (ULONG)adapterExtension->AdminCqPhys.HighPart);

    DbgPrint("STORNVME: init: admin queues programmed\n");
    /* 3. Enable: NVM command set, 4K pages, 64B SQE, 16B CQE */
    cc = NVME_CC_EN | (0UL << NVME_CC_MPS_SHIFT) |
        (NVME_CC_IOSQES_64 << NVME_CC_IOSQES_SHIFT) |
        (NVME_CC_IOCQES_16 << NVME_CC_IOCQES_SHIFT);
    ScsiPortWriteRegisterUlong((PULONG)(regs + NVME_REG_CC), cc);
    for (i = 0; i < toMs; i++)
    {
        csts = ScsiPortReadRegisterUlong((PULONG)(regs + NVME_REG_CSTS));
        if (csts & NVME_CSTS_CFS)
            return FALSE;
        if (csts & NVME_CSTS_RDY)
            break;
        ScsiPortStallExecution(1000);
    }
    if ((csts & NVME_CSTS_RDY) == 0)
        return FALSE;

    DbgPrint("STORNVME: init: RDY1 set\n");
    /* 4. Identify Controller (CNS=1, NSID 0) */
    RtlZeroMemory(adapterExtension->AdminSq, 4096);
    RtlZeroMemory(adapterExtension->AdminCq, 4096);
    RtlZeroMemory(adapterExtension->IdentifyBuf, 4096);
    adapterExtension->SqTail = 0;
    adapterExtension->CqHead = 0;
    adapterExtension->CqPhase = 1;
    adapterExtension->NextCid = 1;

    if (!NvmeAdminCmd(adapterExtension, db, NVME_ADMIN_IDENTIFY, 0, 1, 0,
        adapterExtension->IdentifyPhys.LowPart, (ULONG)adapterExtension->IdentifyPhys.HighPart, &status))
        return FALSE;
    nn = *(PULONG)((PUCHAR)adapterExtension->IdentifyBuf + 520);
    vid = *(PUSHORT)adapterExtension->IdentifyBuf;
    if (status != 0)
        KeBugCheckEx(NVME_GATE_N2_IDENT, nn, vid, status, 0);

    DbgPrint("STORNVME: init: identify ok NN=%lu\n", nn);
    /* 5. One IO queue pair: Set Features requests 1 IO CQ + 1 IO SQ. */
    if (!NvmeAdminCmd(adapterExtension, db, NVME_ADMIN_SET_FEATURES, 0,
        NVME_FEAT_NUM_QUEUES, 0, 0, 0, &status) || status != 0)
        KeBugCheckEx(NVME_GATE_N4_STAGE, 1, status, 0, 0);

    /* ...Create IO CQ (PC=1 physically contiguous, 64 entries)... */
    if (!NvmeAdminCmd(adapterExtension, db, NVME_ADMIN_CREATE_CQ, 0,
        (ULONG)NVME_IO_QID | ((ULONG)(NVME_IO_QDEPTH - 1) << 16),
        0x00000001UL, /* CDW11: PC=1, IEN=0 */
        adapterExtension->IoCqPhys.LowPart, (ULONG)adapterExtension->IoCqPhys.HighPart, &status) ||
        status != 0)
        KeBugCheckEx(NVME_GATE_N4_STAGE, 2, status, 0, 0);

    /* ...Create IO SQ (QID 1 -> CQ 1, PC=1, medium priority)... */
    if (!NvmeAdminCmd(adapterExtension, db, NVME_ADMIN_CREATE_SQ, 0,
        (ULONG)NVME_IO_QID | ((ULONG)(NVME_IO_QDEPTH - 1) << 16),
        ((ULONG)NVME_IO_QID << 16) | 0x00000001UL, /* CDW11: CQID, PC=1 */
        adapterExtension->IoSqPhys.LowPart, (ULONG)adapterExtension->IoSqPhys.HighPart, &status) ||
        status != 0)
        KeBugCheckEx(NVME_GATE_N4_STAGE, 3, status, 0, 0);

    DbgPrint("STORNVME: init: queues created\n");
    /* 6. Identify Namespace 1 (CNS=0): NSZE at offset 0 (64-bit LBA count) */
    RtlZeroMemory(adapterExtension->NsBuf, 4096);
    if (!NvmeAdminCmd(adapterExtension, db, NVME_ADMIN_IDENTIFY, 1, 0, 0,
        adapterExtension->NsPhys.LowPart, (ULONG)adapterExtension->NsPhys.HighPart, &status))
        KeBugCheckEx(NVME_GATE_N4_STAGE, 4, status, 0, 0);
    nszeLo = *(PULONG)((PUCHAR)adapterExtension->NsBuf + 0);
    nszeHi = *(PULONG)((PUCHAR)adapterExtension->NsBuf + 4);
    adapterExtension->NszeLo = nszeLo;
    adapterExtension->NszeHi = nszeHi;
    if (status != 0)
        KeBugCheckEx(NVME_GATE_N3_NS, nszeLo, nszeHi, status, 1);

    /* 7. Read LBA 0 (1 block) into ReadBuf. */
    RtlZeroMemory(adapterExtension->IoSq, 4096);
    RtlZeroMemory(adapterExtension->IoCq, 4096);
    adapterExtension->IoSqTail = 0;
    adapterExtension->IoCqHead = 0;
    adapterExtension->IoCqPhase = 1;
    RtlZeroMemory(adapterExtension->ReadBuf, 4096);
    if (!NvmeIoCmd(adapterExtension, db, 0x02, 1, 0, 0, 1,
        adapterExtension->ReadPhys.LowPart, (ULONG)adapterExtension->ReadPhys.HighPart, &status))
        KeBugCheckEx(NVME_GATE_N4_STAGE, 5, status, 0, 0);
    /* Diagnostic checkpoint: reports the first two data dwords and the
       completion status; fires only when the init-time read fails. */
    if (status != 0)
        KeBugCheckEx(NVME_GATE_N4_READ, *(PULONG)adapterExtension->ReadBuf,
            *((PULONG)adapterExtension->ReadBuf + 1), status, 0);

    return TRUE;
}

/* scsiport only calls StartIo again after NextRequest. */
static BOOLEAN
NvmeCompleteSrb(
    __in PNVME_ADAPTER_EXTENSION adapterExtension,
    __in PSCSI_REQUEST_BLOCK Srb)
{
    ScsiPortNotification(RequestComplete, adapterExtension, Srb);
    ScsiPortNotification(NextRequest, adapterExtension, NULL);
    return TRUE;
}

BOOLEAN
NTAPI
NvmeHwStartIo(
    __in PVOID DeviceExtension,
    __in PSCSI_REQUEST_BLOCK Srb)
{
    PNVME_ADAPTER_EXTENSION adapterExtension = (PNVME_ADAPTER_EXTENSION)DeviceExtension;
    PUCHAR db;
    PCDB cdb;
    ULONG status;
    ULONG i, lbaLo, lbaHi, blocks;
    ULONG requested;
    PUCHAR data;

    if (Srb->Function == SRB_FUNCTION_RESET_DEVICE ||
        Srb->Function == SRB_FUNCTION_FLUSH)
    {
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        return NvmeCompleteSrb(adapterExtension, Srb);
    }

    if (Srb->Function != SRB_FUNCTION_EXECUTE_SCSI)
    {
        Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
        return NvmeCompleteSrb(adapterExtension, Srb);
    }

    db = (PUCHAR)adapterExtension->RegBase + NVME_REG_DOORBELL;
    cdb = (PCDB)Srb->Cdb;
    DbgPrint("STORNVME: SRB fn=%u op=%02x xfer=%lu srb=%p\n",
        Srb->Function, cdb->CDB6GENERIC.OperationCode, Srb->DataTransferLength, Srb);
    requested = Srb->DataTransferLength;
    Srb->SrbStatus = SRB_STATUS_INVALID_REQUEST;
    Srb->ScsiStatus = SCSISTAT_GOOD;
    Srb->DataTransferLength = 0;

    switch (cdb->CDB6GENERIC.OperationCode)
    {
    case SCSIOP_INQUIRY:
    {
        static const UCHAR inquiry[36] = {
            0x00, 0x00, 0x05, 0x02, 0x1F, 0x00, 0x00, 0x00,
            'R','e','a','c','t','O','S',' ',
            'N','V','M','e',' ','D','i','s','k',' ',' ',' ',' ',' ',' ',' ',
            '1','.','0',' '
        };
        ULONG len = requested < 36 ? requested : 36;
        if (Srb->DataBuffer && len)
            RtlCopyMemory(Srb->DataBuffer, inquiry, len);
        Srb->DataTransferLength = len;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    }

    case SCSIOP_READ_CAPACITY:
    {
        UCHAR cap[8];
        ULONG lastLo = adapterExtension->NszeLo - 1;
        if (requested < 8 || !Srb->DataBuffer)
            break;
        /* Last LBA (BE) + block length 512 (BE) */
        cap[0] = (UCHAR)(lastLo >> 24); cap[1] = (UCHAR)(lastLo >> 16);
        cap[2] = (UCHAR)(lastLo >> 8);  cap[3] = (UCHAR)lastLo;
        cap[4] = 0; cap[5] = 0; cap[6] = 0x02; cap[7] = 0x00;
        RtlCopyMemory(Srb->DataBuffer, cap, 8);
        Srb->DataTransferLength = 8;
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    }

    case SCSIOP_READ:
    case SCSIOP_WRITE:
    {
        BOOLEAN isWrite = (cdb->CDB6GENERIC.OperationCode == SCSIOP_WRITE);
        lbaLo = ((ULONG)cdb->CDB10.LogicalBlockByte0 << 24) |
                ((ULONG)cdb->CDB10.LogicalBlockByte1 << 16) |
                ((ULONG)cdb->CDB10.LogicalBlockByte2 << 8) |
                (ULONG)cdb->CDB10.LogicalBlockByte3;
        lbaHi = 0;
        blocks = ((ULONG)cdb->CDB10.TransferBlocksMsb << 8) |
                 (ULONG)cdb->CDB10.TransferBlocksLsb;
        if (blocks == 0 || !Srb->DataBuffer)
            break;
        data = (PUCHAR)Srb->DataBuffer;
        for (i = 0; i < blocks; i++)
        {
            if (isWrite)
                RtlCopyMemory(adapterExtension->ReadBuf, data + i * 512, 512);
            if (!NvmeIoCmd(adapterExtension, db, isWrite ? NVME_IO_WRITE : NVME_IO_READ,
                1, lbaLo + i, lbaHi, 1,
                adapterExtension->ReadPhys.LowPart,
                (ULONG)adapterExtension->ReadPhys.HighPart, &status) || status != 0)
                break;
            if (!isWrite)
                RtlCopyMemory(data + i * 512, adapterExtension->ReadBuf, 512);
        }
        if (i == blocks)
        {
            Srb->DataTransferLength = blocks * 512;
            Srb->SrbStatus = SRB_STATUS_SUCCESS;
        }
        break;
    }

    case SCSIOP_MODE_SENSE:
    {
        /* Header only: no block descriptors, not write-protected. */
        static const UCHAR header[4] = { 0x03, 0x00, 0x00, 0x00 };
        if (requested < sizeof(header) || !Srb->DataBuffer)
            break;
        RtlCopyMemory(Srb->DataBuffer, header, sizeof(header));
        Srb->DataTransferLength = sizeof(header);
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;
    }

    case SCSIOP_TEST_UNIT_READY:
    case SCSIOP_START_STOP_UNIT:
    case SCSIOP_MEDIUM_REMOVAL:
    case SCSIOP_VERIFY:
    case SCSIOP_SYNCHRONIZE_CACHE:
        Srb->SrbStatus = SRB_STATUS_SUCCESS;
        break;

    default:
        break;
    }

    return NvmeCompleteSrb(adapterExtension, Srb);
}

BOOLEAN
NTAPI
NvmeHwInterrupt(
    __in PVOID DeviceExtension)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    return FALSE;
}

BOOLEAN
NTAPI
NvmeHwResetBus(
    __in PVOID DeviceExtension,
    __in ULONG PathId)
{
    UNREFERENCED_PARAMETER(DeviceExtension);
    UNREFERENCED_PARAMETER(PathId);
    return TRUE;
}

ULONG
NTAPI
NvmeHwFindAdapter(
    __in PVOID DeviceExtension,
    __in PVOID HwContext,
    __in PVOID BusInformation,
    __in PCHAR ArgumentString,
    __inout PPORT_CONFIGURATION_INFORMATION ConfigInfo,
    __in PBOOLEAN Reserved3)
{
    ULONG pci_cfg_len, slot;
    BOOLEAN found;
    UCHAR pci_cfg_buf[sizeof(PCI_COMMON_CONFIG)];
    PPCI_COMMON_CONFIG pciConfigData;
    PNVME_ADAPTER_EXTENSION adapterExtension;
    PVOID regBase = NULL;
    ULONG bar0, capLo, capHi, vs;
    ULONG vendorDev;
    SCSI_PHYSICAL_ADDRESS ioAddr;

    UNREFERENCED_PARAMETER(HwContext);
    UNREFERENCED_PARAMETER(BusInformation);
    UNREFERENCED_PARAMETER(ArgumentString);
    UNREFERENCED_PARAMETER(Reserved3);

    adapterExtension = (PNVME_ADAPTER_EXTENSION)DeviceExtension;

    /* SCSIPORT calls us once per bus: scan all PCI slots ourselves for the
       NVM class (01/08). Cursor persists in the extension; Again=TRUE asks
       for another call for additional adapters on this bus. */
    found = FALSE;
    for (slot = adapterExtension->NextSlot; slot < 32 * 8; slot++)
    {
        pci_cfg_len = ScsiPortGetBusData(
            adapterExtension,
            PCIConfiguration,
            ConfigInfo->SystemIoBusNumber,
            slot,
            pci_cfg_buf,
            sizeof(PCI_COMMON_CONFIG));
        if (pci_cfg_len != sizeof(PCI_COMMON_CONFIG))
            continue;
        pciConfigData = (PPCI_COMMON_CONFIG)pci_cfg_buf;
        if (pciConfigData->VendorID == 0xFFFF)
            continue;
        if (pciConfigData->BaseClass == NVME_PCI_CLASS_BASE &&
            pciConfigData->SubClass == NVME_PCI_CLASS_SUB)
        {
            found = TRUE;
            break;
        }
    }
    if (!found)
    {
        *Reserved3 = FALSE;
        return SP_RETURN_NOT_FOUND;
    }
    adapterExtension->NextSlot = slot + 1;
    *Reserved3 = TRUE;
    DbgPrint("STORNVME: claim bus %lu slot 0x%lx ven %04x dev %04x\n",
        ConfigInfo->SystemIoBusNumber, slot,
        pciConfigData->VendorID, pciConfigData->DeviceID);
    adapterExtension->SlotNumber = slot;
    ConfigInfo->SlotNumber = slot;

    pciConfigData = (PPCI_COMMON_CONFIG)pci_cfg_buf;
    adapterExtension->VendorID = pciConfigData->VendorID;
    adapterExtension->DeviceID = pciConfigData->DeviceID;
    adapterExtension->RevisionID = pciConfigData->RevisionID;
    adapterExtension->SystemIoBusNumber = ConfigInfo->SystemIoBusNumber;

    bar0 = pciConfigData->u.type0.BaseAddresses[0] & 0xFFFFFFF0UL;
    adapterExtension->NvmeBaseAddress = bar0;

    /* Report the BAR resource via AccessRanges so IoReportDetectedDevice
       publishes a real memory range (a zero-range legacy claim triggers an
       APIC/PnP stall before the Setup UI runs). */
    if (ConfigInfo->AccessRanges != NULL)
    {
        ConfigInfo->NumberOfAccessRanges = 1;
        (*(ConfigInfo->AccessRanges))[0].RangeStart.QuadPart = bar0;
        (*(ConfigInfo->AccessRanges))[0].RangeLength = 0x4000;
        (*(ConfigInfo->AccessRanges))[0].RangeInMemory = TRUE;
    }
    ConfigInfo->BusInterruptLevel = 0;
    ConfigInfo->BusInterruptVector = 0;

    /* The PCI resource itself is already published via AccessRanges; avoid
       passing a NULL device object to HalAssignSlotResources because this tree's
       tree HAL handler may dereference it before filling out the list. */

    ioAddr.QuadPart = bar0;
    regBase = ScsiPortGetDeviceBase(adapterExtension,
        ConfigInfo->AdapterInterfaceType,
        ConfigInfo->SystemIoBusNumber,
        ioAddr,
        0x4000,
        FALSE);

    DbgPrint("STORNVME: BAR0 0x%lx -> %p\n", bar0, regBase);
    if (regBase == NULL)
        KeBugCheckEx(NVME_GATE_N4_STAGE, 10, bar0, ConfigInfo->NumberOfAccessRanges, 0);

    adapterExtension->RegBase = regBase;
    capLo = ScsiPortReadRegisterUlong((PULONG)((PUCHAR)regBase + NVME_REG_CAP_LO));
    capHi = ScsiPortReadRegisterUlong((PULONG)((PUCHAR)regBase + NVME_REG_CAP_HI));
    vs = ScsiPortReadRegisterUlong((PULONG)((PUCHAR)regBase + NVME_REG_VS));
    adapterExtension->CapLo = capLo;
    adapterExtension->CapHi = capHi;
    adapterExtension->Version = vs;

    adapterExtension->DbStride = (ULONG)4 << (adapterExtension->CapHi & 0xF);

    /* 7 x 4K NonCached buffers via Mm* (scsiport's DMA path faults here). */
    DbgPrint("STORNVME: uncached alloc...\n");
    {
        PHYSICAL_ADDRESS lowA, highA, boundA;
        lowA.QuadPart = 0;
        highA.QuadPart = 0xFFFFFFFFFFFFFFFFULL;
        boundA.QuadPart = 0;
        adapterExtension->AdminSq = MmAllocateContiguousMemorySpecifyCache(
            28672, lowA, highA, boundA, MmNonCached);
    }
    DbgPrint("STORNVME: uncached = %p\n", adapterExtension->AdminSq);
    if (adapterExtension->AdminSq == NULL)
        KeBugCheckEx(NVME_GATE_N4_STAGE, 14, 28672, 0, 0);
    adapterExtension->AdminCq = (PVOID)((PUCHAR)adapterExtension->AdminSq + 4096);
    adapterExtension->IdentifyBuf = (PVOID)((PUCHAR)adapterExtension->AdminSq + 8192);
    adapterExtension->IoSq = (PVOID)((PUCHAR)adapterExtension->AdminSq + 12288);
    adapterExtension->IoCq = (PVOID)((PUCHAR)adapterExtension->AdminSq + 16384);
    adapterExtension->NsBuf = (PVOID)((PUCHAR)adapterExtension->AdminSq + 20480);
    adapterExtension->ReadBuf = (PVOID)((PUCHAR)adapterExtension->AdminSq + 24576);
    RtlZeroMemory(adapterExtension->AdminSq, 28672);
    adapterExtension->AdminSqPhys = MmGetPhysicalAddress(adapterExtension->AdminSq);
    adapterExtension->AdminCqPhys = MmGetPhysicalAddress(adapterExtension->AdminCq);
    adapterExtension->IdentifyPhys = MmGetPhysicalAddress(adapterExtension->IdentifyBuf);
    adapterExtension->IoSqPhys = MmGetPhysicalAddress(adapterExtension->IoSq);
    adapterExtension->IoCqPhys = MmGetPhysicalAddress(adapterExtension->IoCq);
    adapterExtension->NsPhys = MmGetPhysicalAddress(adapterExtension->NsBuf);
    adapterExtension->ReadPhys = MmGetPhysicalAddress(adapterExtension->ReadBuf);
    DbgPrint("STORNVME: phys sq=%llx cq=%llx id=%llx iosq=%llx iocq=%llx ns=%llx rd=%llx\n",
        adapterExtension->AdminSqPhys.QuadPart, adapterExtension->AdminCqPhys.QuadPart,
        adapterExtension->IdentifyPhys.QuadPart, adapterExtension->IoSqPhys.QuadPart,
        adapterExtension->IoCqPhys.QuadPart, adapterExtension->NsPhys.QuadPart,
        adapterExtension->ReadPhys.QuadPart);
        /* Diagnostic checkpoint: verifies the 4K-spaced DMA layout;
           fires only on mislayout. */
        {
            ULONGLONG base = adapterExtension->AdminSqPhys.QuadPart;
            ULONG dSq = (ULONG)(adapterExtension->IoSqPhys.QuadPart - base);
            ULONG dIoCq = (ULONG)(adapterExtension->IoCqPhys.QuadPart - base);
            ULONG dRd = (ULONG)(adapterExtension->ReadPhys.QuadPart - base);
            ULONG dAdCq = (ULONG)(adapterExtension->AdminCqPhys.QuadPart - base);
            ULONG dId = (ULONG)(adapterExtension->IdentifyPhys.QuadPart - base);
            ULONG dNs = (ULONG)(adapterExtension->NsPhys.QuadPart - base);
            if (dAdCq != 0x1000 || dId != 0x2000 || dSq != 0x3000 ||
                dIoCq != 0x4000 || dNs != 0x5000 || dRd != 0x6000 ||
                (base & 0xFFF) != 0)
                KeBugCheckEx(NVME_GATE_N4_STAGE, 6, (dAdCq << 16) | (dId & 0xFFFF),
                    (dSq << 16) | (dIoCq & 0xFFFF), (dNs << 16) | (dRd & 0xFFFF));
        }
    adapterExtension->DbStride = (ULONG)4 << (adapterExtension->CapHi & 0xF);

    ConfigInfo->Master = FALSE; /* we do our own DMA via Mm* (avoids scsiport DMA-assert path) */
    ConfigInfo->AlignmentMask = 0x3;
    ConfigInfo->ScatterGather = TRUE;
    ConfigInfo->DmaWidth = Width32Bits;
    ConfigInfo->WmiDataProvider = FALSE;
    ConfigInfo->Dma32BitAddresses = TRUE;
    ConfigInfo->Dma64BitAddresses = TRUE;
    ConfigInfo->MaximumNumberOfTargets = 1;
    ConfigInfo->ResetTargetSupported = TRUE;
    ConfigInfo->NumberOfPhysicalBreaks = 0x21;
    ConfigInfo->MaximumNumberOfLogicalUnits = 1;
    ConfigInfo->NumberOfBuses = 1;
    ConfigInfo->MaximumTransferLength = 128 * 1024;

    return SP_RETURN_FOUND;
}

ULONG
NTAPI
DriverEntry(
    __in PVOID DriverObject,
    __in PVOID RegistryPath)
{
    UNREFERENCED_PARAMETER(DriverObject);
    UNREFERENCED_PARAMETER(RegistryPath);

    ULONG status;
    HW_INITIALIZATION_DATA hwInitializationData = { 0 };

    hwInitializationData.HwInitializationDataSize = sizeof(HW_INITIALIZATION_DATA);

    hwInitializationData.HwStartIo = NvmeHwStartIo;
    hwInitializationData.HwResetBus = NvmeHwResetBus;
    hwInitializationData.HwInterrupt = NvmeHwInterrupt;
    hwInitializationData.HwInitialize = NvmeHwInitialize;
    hwInitializationData.HwFindAdapter = NvmeHwFindAdapter;

    hwInitializationData.TaggedQueuing = TRUE;
    hwInitializationData.AutoRequestSense = TRUE;
    hwInitializationData.MultipleRequestPerLu = TRUE;
    hwInitializationData.NeedPhysicalAddresses = TRUE;

    hwInitializationData.NumberOfAccessRanges = 6;
    hwInitializationData.AdapterInterfaceType = PCIBus;
    hwInitializationData.MapBuffers = TRUE;

    hwInitializationData.SrbExtensionSize = 0;
    hwInitializationData.DeviceExtensionSize = sizeof(NVME_ADAPTER_EXTENSION);

    status = ScsiPortInitialize(DriverObject,
        RegistryPath,
        &hwInitializationData,
        NULL);

    return status;
}
