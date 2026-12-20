/* ============================================================================
 * ahci.h -- AHCI (SATA) Disk Driver
 *
 * Advanced Host Controller Interface for SATA drives.
 * Detected via PCI class 0x01 (storage), subclass 0x06 (AHCI).
 * Uses MMIO via PCI BAR5 (ABAR) for HBA register access.
 *
 * References:
 *   - AHCI 1.3.1 specification
 *   - Serial ATA specification (FIS types)
 *
 * QEMU flag: -device ahci,id=ahci0
 *            -device ide-hd,drive=disk1,bus=ahci0.0
 * ============================================================================ */

#pragma once

#include "kernel/types.h"
#include "kernel/sched/event.h"
#include "kernel/sched/spinlock.h"

/* ---- PCI identification ---- */
#define AHCI_PCI_CLASS      0x01   /* Mass Storage */
#define AHCI_PCI_SUBCLASS   0x06   /* SATA (AHCI) */

/* ---- AHCI HBA memory registers (offsets from ABAR) ---- */
#define AHCI_CAP            0x00   /* Host Capabilities */
#define AHCI_GHC            0x04   /* Global Host Control */
#define AHCI_IS             0x08   /* Interrupt Status */
#define AHCI_PI             0x0C   /* Ports Implemented */
#define AHCI_VS             0x10   /* Version */
#define AHCI_CAP2           0x24   /* Extended Capabilities */
#define AHCI_BOHC           0x28   /* BIOS/OS Handoff Control and Status */

/* CAP2 bits */
#define AHCI_CAP2_BOH       (1U << 0)   /* BIOS/OS Handoff supported */

/* BOHC bits */
#define AHCI_BOHC_BOS       (1U << 0)   /* BIOS Owned Semaphore */
#define AHCI_BOHC_OOS       (1U << 1)   /* OS Owned Semaphore */
#define AHCI_BOHC_BB        (1U << 4)   /* BIOS Busy (BIOS is cleaning up) */

/* GHC bits */
#define AHCI_GHC_AE         (1U << 31)  /* AHCI Enable */
#define AHCI_GHC_IE         (1U << 1)   /* Interrupt Enable */
#define AHCI_GHC_HR         (1U << 0)   /* HBA Reset */

/* CAP bits */
#define AHCI_CAP_NP_MASK    0x1F        /* Number of ports (0-based) */
#define AHCI_CAP_NCS_SHIFT  8           /* Number of command slots shift */
#define AHCI_CAP_NCS_MASK   0x1F00      /* Number of command slots mask */
#define AHCI_CAP_SCLO       (1U << 24)  /* Supports Command List Override */
#define AHCI_CAP_SXS        (1U << 5)   /* Supports External SATA (eSATA) */
#define AHCI_CAP_SMPS       (1U << 28)  /* Supports Mechanical Presence Switch */
#define AHCI_CAP_SNCQ       (1U << 30)  /* Supports Native Command Queuing */
#define AHCI_CAP_S64A       (1U << 31)  /* Supports 64-bit Addressing */

/* ---- Port registers (offset = 0x100 + port * 0x80) ---- */
#define AHCI_PORT_BASE      0x100
#define AHCI_PORT_SIZE      0x80

#define AHCI_PxCLB          0x00   /* Command List Base Address (low) */
#define AHCI_PxCLBU         0x04   /* Command List Base Address (high) */
#define AHCI_PxFB           0x08   /* FIS Base Address (low) */
#define AHCI_PxFBU          0x0C   /* FIS Base Address (high) */
#define AHCI_PxIS           0x10   /* Interrupt Status */
#define AHCI_PxIE           0x14   /* Interrupt Enable */
#define AHCI_PxCMD          0x18   /* Command and Status */
#define AHCI_PxTFD          0x20   /* Task File Data */
#define AHCI_PxSIG          0x24   /* Signature */
#define AHCI_PxSSTS         0x28   /* SATA Status (SCR0: SStatus) */
#define AHCI_PxSCTL         0x2C   /* SATA Control (SCR2: SControl) */
#define AHCI_PxSERR         0x30   /* SATA Error (SCR1: SError) */
#define AHCI_PxSACT         0x34   /* SATA Active */
#define AHCI_PxCI           0x38   /* Command Issue */

/* PxIS interrupt status bits (write-1-to-clear) */
#define AHCI_PxIS_DHRS      (1U << 0)   /* D2H Register FIS Interrupt */
#define AHCI_PxIS_PSS       (1U << 1)   /* PIO Setup FIS Interrupt */
#define AHCI_PxIS_DSS       (1U << 2)   /* DMA Setup FIS Interrupt */
#define AHCI_PxIS_SDBS      (1U << 3)   /* Set Device Bits Interrupt */
#define AHCI_PxIS_UFS       (1U << 4)   /* Unknown FIS Interrupt */
#define AHCI_PxIS_DPS       (1U << 5)   /* Descriptor Processed */
#define AHCI_PxIS_PCS       (1U << 6)   /* Port Connect Change Status */
#define AHCI_PxIS_PRCS      (1U << 22)  /* PhyRdy Change Status */
#define AHCI_PxIS_IPMS      (1U << 23)  /* Incorrect Port Multiplier Status */
#define AHCI_PxIS_OFS       (1U << 24)  /* Overflow Status (non-fatal) */
#define AHCI_PxIS_INFS      (1U << 26)  /* Interface Non-Fatal Error */
#define AHCI_PxIS_IFS       (1U << 27)  /* Interface Fatal Error */
#define AHCI_PxIS_HBDS      (1U << 28)  /* Host Bus Data Error (fatal) */
#define AHCI_PxIS_HBFS      (1U << 29)  /* Host Bus Fatal Error */
#define AHCI_PxIS_TFES      (1U << 30)  /* Task File Error Status */
#define AHCI_PxIS_CPDS      (1U << 31)  /* Cold Port Detect Status */

/* Composite error masks */
#define AHCI_PxIS_FATAL     (AHCI_PxIS_HBFS | AHCI_PxIS_HBDS | \
                             AHCI_PxIS_IFS  | AHCI_PxIS_TFES)
#define AHCI_PxIS_NONFATAL  (AHCI_PxIS_INFS | AHCI_PxIS_OFS)

/* PxSERR diagnostic and error bits (write-1-to-clear) */
#define AHCI_PxSERR_DIAG_X  (1U << 26)  /* Exchanged (hot-plug event) */
#define AHCI_PxSERR_DIAG_N  (1U << 16)  /* PhyRdy change detected */
#define AHCI_PxSERR_ERR_E   (1U << 11)  /* Internal error */
#define AHCI_PxSERR_ERR_C   (1U << 9)   /* Non-recovered persistent comm error */
#define AHCI_PxSERR_ERR_T   (1U << 8)   /* Non-recovered transient data integrity */
#define AHCI_PxSERR_ERR_M   (1U << 1)   /* Recovered communication error (CRC) */

/* PxCMD bits */
#define AHCI_PxCMD_ST       (1U << 0)   /* Start */
#define AHCI_PxCMD_FRE      (1U << 4)   /* FIS Receive Enable */
#define AHCI_PxCMD_FR       (1U << 14)  /* FIS Receive Running */
#define AHCI_PxCMD_CR       (1U << 15)  /* Command List Running */
#define AHCI_PxCMD_HPCP     (1U << 18)  /* Hot Plug Capable Port */
#define AHCI_PxCMD_MPSP     (1U << 19)  /* Mechanical Presence Switch Present */
#define AHCI_PxCMD_ESP      (1U << 21)  /* External SATA Port */

/* PxTFD bits */
#define AHCI_PxTFD_ERR      (1U << 0)   /* Error */
#define AHCI_PxTFD_DRQ      (1U << 3)   /* Data Request */
#define AHCI_PxTFD_BSY      (1U << 7)   /* Busy */

/* PxSSTS: Device Detection (bits 3:0) */
#define AHCI_SSTS_DET_MASK  0x0F
#define AHCI_SSTS_DET_OK    0x03        /* Device and PHY communication established */
#define AHCI_SSTS_IPM_MASK  0xF00
#define AHCI_SSTS_IPM_ACTIVE 0x100      /* Active state */

/* Port signature values */
#define AHCI_SIG_ATA        0x00000101  /* SATA drive */
#define AHCI_SIG_ATAPI      0xEB140101  /* SATAPI device (LBAMid=0x14, LBAHi=0xEB) */
#define AHCI_SIG_SEMB       0xC33C0101  /* Enclosure management bridge */
#define AHCI_SIG_PM         0x96690101  /* Port multiplier */

/* ---- FIS types ---- */
#define FIS_TYPE_REG_H2D    0x27   /* Register FIS -- Host to Device */
#define FIS_TYPE_REG_D2H    0x34   /* Register FIS -- Device to Host */
#define FIS_TYPE_DMA_ACT    0x39   /* DMA Activate FIS */
#define FIS_TYPE_DMA_SETUP  0x41   /* DMA Setup FIS */
#define FIS_TYPE_DATA       0x46   /* Data FIS */
#define FIS_TYPE_PIO_SETUP  0x5F   /* PIO Setup FIS */

/* ---- ATA commands ---- */
#define ATA_CMD_IDENTIFY         0xEC
#define ATA_CMD_IDENTIFY_PACKET  0xA1   /* IDENTIFY PACKET DEVICE (ATAPI) */
#define ATA_CMD_PACKET           0xA0   /* PACKET command (ATAPI) */
#define ATA_CMD_READ_DMA_EX      0x25   /* READ DMA EXT (LBA48) */
#define ATA_CMD_WRITE_DMA_EX     0x35   /* WRITE DMA EXT (LBA48) */
#define ATA_CMD_WRITE_DMA_FUA_EX 0x3D   /* WRITE DMA FUA EXT (LBA48, FUA) */
#define ATA_CMD_CACHE_FLUSH_EX   0xEA   /* CACHE FLUSH EXT */
#define ATA_CMD_READ_FPDMA       0x60   /* READ FPDMA QUEUED (NCQ) */
#define ATA_CMD_WRITE_FPDMA      0x61   /* WRITE FPDMA QUEUED (NCQ) */

/* ---- SCSI commands (used inside ATAPI PACKET) ---- */
#define SCSI_TEST_UNIT_READY  0x00
#define SCSI_REQUEST_SENSE    0x03   /* REQUEST SENSE (retrieve error info) */
#define SCSI_INQUIRY          0x12
#define SCSI_READ_CAPACITY    0x25   /* READ CAPACITY (10) */
#define SCSI_READ_10          0x28   /* READ (10) */
#define SCSI_GET_CONFIGURATION 0x46  /* GET CONFIGURATION (MMC) */
#define SCSI_READ_12          0xA8   /* READ (12) */

/* ---- SCSI Sense Keys (shared single source of truth) ---- */
#include "kernel/drivers/scsi.h"

/* ---- Common ASC/ASCQ codes ---- */
#define SCSI_ASC_NO_MEDIUM      0x3A   /* Medium not present */
#define SCSI_ASC_BECOMING_READY 0x04   /* Logical unit not ready */
#define SCSI_ASC_MEDIA_CHANGED  0x28   /* Not ready to ready transition */
#define SCSI_ASC_POWER_ON       0x29   /* Power-on or reset occurred */
#define SCSI_ASC_INVALID_OPCODE 0x20   /* Invalid command operation code */
#define SCSI_ASC_INVALID_FIELD  0x24   /* Invalid field in CDB */
#define SCSI_ASC_READ_ERROR     0x11   /* Unrecovered read error */

/* ---- ATAPI error codes (returned by atapi_request_sense) ---- */
#define ATAPI_OK               0    /* Success */
#define ATAPI_ERR_NOMEDIUM    -10   /* No disc in drive */
#define ATAPI_ERR_BECOMING    -11   /* Drive spinning up (retry after delay) */
#define ATAPI_ERR_MEDIACHANGE -12   /* Disc changed (cache invalidation needed) */
#define ATAPI_ERR_IO          -13   /* Medium or hardware error */
#define ATAPI_ERR_INVALID     -14   /* Invalid command or parameter */
#define ATAPI_ERR_ABORTED     -15   /* Command aborted (retry) */
#define ATAPI_ERR_SENSE_FAIL  -16   /* REQUEST SENSE itself failed */
#define ATAPI_ERR_NOT_ISSUED  -17   /* refused before it reached the drive (no slot, bad buffer) */
#define ATAPI_ERR_TIMEOUT     -18   /* no completion; the port was reset, so no sense data */

/* ---- MMC Profile Codes (GET CONFIGURATION) ---- */
#define MMC_PROF_NONE         0x0000  /* No current profile */
#define MMC_PROF_NON_REMOVABLE 0x0001 /* Non-removable disc */
#define MMC_PROF_REMOVABLE    0x0002  /* Removable disc */
#define MMC_PROF_CD_ROM       0x0008  /* CD-ROM */
#define MMC_PROF_CD_R         0x0009  /* CD-R */
#define MMC_PROF_CD_RW        0x000A  /* CD-RW */
#define MMC_PROF_DVD_ROM      0x0010  /* DVD-ROM */
#define MMC_PROF_DVD_R        0x0011  /* DVD-R Sequential */
#define MMC_PROF_DVD_RAM      0x0012  /* DVD-RAM */
#define MMC_PROF_DVD_RW_RO    0x0013  /* DVD-RW Restricted Overwrite */
#define MMC_PROF_DVD_RW_SEQ   0x0014  /* DVD-RW Sequential */
#define MMC_PROF_DVD_R_DL_SEQ 0x0015  /* DVD-R DL Sequential */
#define MMC_PROF_DVD_R_DL_LJ  0x0016  /* DVD-R DL Layer Jump */
#define MMC_PROF_DVD_PLUS_RW  0x001A  /* DVD+RW */
#define MMC_PROF_DVD_PLUS_R   0x001B  /* DVD+R */
#define MMC_PROF_DVD_PLUS_RW_DL 0x002A /* DVD+RW DL */
#define MMC_PROF_DVD_PLUS_R_DL 0x002B  /* DVD+R DL */
#define MMC_PROF_BD_ROM       0x0040  /* BD-ROM */
#define MMC_PROF_BD_R_SRM     0x0041  /* BD-R Sequential */
#define MMC_PROF_BD_R_RRM     0x0042  /* BD-R Random */
#define MMC_PROF_BD_RE        0x0043  /* BD-RE */

/* Profile capability flags (bitmap in ahci_port.profile_flags) */
#define ATAPI_CAP_CD_READ     (1U << 0)   /* Can read CD */
#define ATAPI_CAP_CD_WRITE    (1U << 1)   /* Can write CD-R/RW */
#define ATAPI_CAP_DVD_READ    (1U << 2)   /* Can read DVD */
#define ATAPI_CAP_DVD_WRITE   (1U << 3)   /* Can write DVD±R/RW */
#define ATAPI_CAP_BD_READ     (1U << 4)   /* Can read Blu-ray */
#define ATAPI_CAP_BD_WRITE    (1U << 5)   /* Can write Blu-ray */

/* ATAPI drive type (derived from profile list) */
#define ATAPI_DRIVE_UNKNOWN   0
#define ATAPI_DRIVE_CD_ONLY   1  /* CD-ROM/R/RW only */
#define ATAPI_DRIVE_DVD_COMBO 2  /* DVD combo (reads CD+DVD) */
#define ATAPI_DRIVE_BD_COMBO  3  /* BD combo (reads CD+DVD+BD) */

/* ---- FIS: Register Host to Device (20 bytes) ---- */
struct fis_reg_h2d {
    uint8_t  fis_type;     /* FIS_TYPE_REG_H2D */
    uint8_t  pmport_c;     /* [7:4] PM Port, [6] reserved, bit 7 = C (command) */
    uint8_t  command;      /* ATA command */
    uint8_t  featurel;     /* Feature low */

    uint8_t  lba0;         /* LBA bits  7:0 */
    uint8_t  lba1;         /* LBA bits 15:8 */
    uint8_t  lba2;         /* LBA bits 23:16 */
    uint8_t  device;       /* Device register (bit 6 = LBA mode) */

    uint8_t  lba3;         /* LBA bits 31:24 */
    uint8_t  lba4;         /* LBA bits 39:32 */
    uint8_t  lba5;         /* LBA bits 47:40 */
    uint8_t  featureh;     /* Feature high */

    uint8_t  countl;       /* Sector count low */
    uint8_t  counth;       /* Sector count high */
    uint8_t  icc;          /* Isochronous command completion */
    uint8_t  control;      /* Control register */

    uint8_t  reserved[4];
} __attribute__((packed));

/* ---- Command header (32 bytes, 32 per port) ---- */
struct ahci_cmd_header {
    uint16_t flags;        /* [4:0] CFL (CFIS len in DWORDs), bit 5=ATAPI,
                              bit 6=W (write), bit 7=P (prefetch) */
    uint16_t prdtl;        /* PRDT entry count */
    uint32_t prdbc;        /* PRD Byte Count (transferred) */
    uint32_t ctba;         /* Command Table Base Address (low) */
    uint32_t ctbau;        /* Command Table Base Address (high) */
    uint32_t reserved[4];
} __attribute__((packed));

/* ---- PRDT entry (16 bytes) ---- */
struct ahci_prdt_entry {
    uint32_t dba;          /* Data Base Address (low) */
    uint32_t dbau;         /* Data Base Address (high) */
    uint32_t reserved;
    uint32_t dbc;          /* Byte Count (bit 31 = interrupt on completion) */
} __attribute__((packed));

/* Max PRDT entries per command table */
#define AHCI_MAX_PRDT    8
/* One PRD's byte count is 22 bits wide, stored minus one: 4 MiB at most. */
#define AHCI_PRD_MAX_BYTES 0x400000u

/* ---- Command table (variable size) ---- */
struct ahci_cmd_tbl {
    uint8_t  cfis[64];     /* Command FIS (up to 64 bytes) */
    uint8_t  acmd[16];     /* ATAPI command (12–16 bytes) */
    uint8_t  reserved[48]; /* Reserved */
    struct ahci_prdt_entry prdt[AHCI_MAX_PRDT];
} __attribute__((packed));

/* ---- NCQ async callback ---- */
typedef void (*ahci_callback_t)(int port, int tag, int status, void *ctx);

/* ---- Per-port error counters ---- */
struct ahci_error_counters {
    uint32_t fatal_errors;      /* HBFS + HBDS + IFS + TFES count */
    uint32_t nonfatal_errors;   /* INFS + OFS count */
    uint32_t crc_errors;        /* PxSERR.ERR.M (recovered comm errors) */
    uint32_t link_resets;       /* COMRESET recovery count */
    uint32_t cmd_failures;      /* Commands that failed after all retries */
};

/* ---- Device type classification ---- */
enum ahci_device_type {
    AHCI_DEV_NULL,    /* No device / unknown signature */
    AHCI_DEV_ATA,     /* SATA hard drive or SSD */
    AHCI_DEV_ATAPI,   /* SATAPI optical / tape drive */
    AHCI_DEV_SEMB,    /* Enclosure management bridge */
    AHCI_DEV_PM,      /* Port multiplier */
};

/* ---- AHCI port state ---- */
struct ahci_port {
    uint8_t  active;       /* 1 if drive attached */
    uint8_t  port_num;     /* Physical port number */
    uint8_t  is_atapi;     /* 1 if ATAPI (optical) device */
    enum ahci_device_type device_type; /* Device classification */
    uint32_t sig;          /* Port signature (PxSIG) */
    uint32_t sector_size;  /* Bytes per sector (512 for HDD, 2048 for optical) */
    uint64_t sectors;      /* Total sector count */
    char     model[41];    /* Model string (null-terminated) */
    char     serial[21];   /* Serial number (null-terminated) */
    volatile uint8_t *regs; /* Port register base (MMIO) */
    struct ahci_cmd_header *cmdlist; /* Command list (32 headers) */
    void    *fis_base;     /* FIS receive buffer (256 bytes) */
    struct ahci_cmd_tbl *cmdtbl[32]; /* Command tables */
    /* Unaligned kmalloc results behind cmdlist / fis_base / cmdtbl[], kept so
     * a port rejected after port_init can be released (port_release). */
    void    *cmdlist_raw;
    void    *fis_raw;
    void    *cmdtbl_raw[32];
    event_t  completion;   /* Per-port I/O completion event (IRQ-driven) */
    /* PxIS.TFES as the ISR saw it before acknowledging PxIS: the error of the
     * non-queued command in flight. PxTFD.ERR is not that signal, since it
     * still shows the previous command's error when the next one starts.
     * Written by the ISR and cleared by ahci_slot_arm, both under
     * ahci_tag_lock, so a sample is never split across an arm. */
    uint32_t tfes_latch;
    uint8_t  retired;      /* 1 once a command engine would not stop: no new
                            * command is issued on this port (ahci_reclaim_slot) */
    struct ahci_error_counters errors; /* Error tracking */
    uint32_t changes;                  /* times a drive came, went or was put out of use */

    /* NCQ state */
    uint8_t  ncq_supported;        /* 1 if both HBA and device support NCQ */
    uint8_t  ncq_closed;           /* 1 once teardown failed every pending tag:
                                    * no issue, and a poll completes as failed.
                                    * Written under tag_lock. */
    uint32_t tags_held;            /* claimed as FAILED by the ISR's fatal path
                                    * but not yet published: their commands are
                                    * not known to have stopped, so only
                                    * ncq_abort_port, after a confirmed engine
                                    * stop, publishes them. Written under
                                    * tag_lock. */
    uint8_t  recovery_queued;      /* 1 while a recovery work item is queued */
    uint8_t  ncq_recovering;       /* 1 while ncq_abort_port owns the port: the
                                    * engine is stopped or mid-COMRESET, so no
                                    * issue and no hot-plug check. Written under
                                    * tag_lock. */
    uint8_t  ncq_depth;            /* Effective max queue depth (1–32) */
    uint32_t tags_allocated;       /* Bitmap of allocated tags */
    uint32_t tags_pending;         /* Bitmap of issued/pending tags */
    uint32_t tags_completed;       /* Bitmap of completed tags (set by ISR) */
    int8_t   tag_status[32];       /* Per-tag completion status (0=ok, -1=err) */
    ahci_callback_t tag_callbacks[32]; /* Async callbacks (NULL = sync) */
    void    *tag_cb_ctx[32];       /* Per-tag callback context */
    /* Serialises NCQ completion: HBA status sampling, the PxIS ack, the tag
     * claim and the failure mark, against a reissue of the same tag. Taken
     * only through ahci_tag_lock. The owner IS the lock word (one CAS), so an
     * NMI landing inside the section can tell its own CPU holds it.
     * Zero-initialised, like ports[]. */
    volatile uint32_t tag_owner;   /* 0 free, else holder's cpu_id + 1 */

    /* TRIM state */
    uint8_t  trim_supported;       /* 1 if device supports DATA SET MANAGEMENT */
    uint8_t  trim_deterministic;   /* 1 if deterministic read after TRIM */

    /* FUA state */
    uint8_t  fua_supported;        /* 1 if device supports Force Unit Access */
    uint8_t  write_cache_enabled;  /* 1 if volatile write cache is enabled */

    /* 4Kn / Advanced Format */
    uint32_t physical_sector_size; /* Physical sector size in bytes (512 or 4096) */
    uint16_t alignment_offset;    /* Logical sectors offset within first physical sector */

    /* ATAPI device info (from IDENTIFY PACKET DEVICE) */
    char     firmware[9];         /* Firmware revision (null-terminated) */
    uint8_t  atapi_scsi_type;     /* SCSI peripheral type (0x05=CD/DVD, 0x00=direct, 0x01=tape) */
    uint8_t  atapi_packet_size;   /* Command packet size: 12 or 16 bytes */
    uint8_t  atapi_drq_type;      /* DRQ timing: 0=slow, 1=IRQ, 2=accelerated */
    uint8_t  atapi_dma_mode;      /* Highest supported DMA mode (0=PIO only) */
    uint8_t  atapi_udma_mode;     /* Highest supported UDMA mode (0xFF=none) */
    uint16_t atapi_sata_caps;     /* SATA capabilities word 76 */
    char     vendor[9];           /* SCSI INQUIRY vendor (8 chars + null) */
    char     product[17];         /* SCSI INQUIRY product (16 chars + null) */
    char     revision[5];         /* SCSI INQUIRY revision (4 chars + null) */

    /* MMC profile / GET CONFIGURATION state */
    uint16_t current_profile;     /* Currently active MMC profile code */
    uint32_t profile_flags;       /* ATAPI_CAP_* bitmap of drive capabilities */
    uint8_t  drive_type;          /* ATAPI_DRIVE_* derived from profile list */
};

/* Max ports supported */
#define AHCI_MAX_PORTS  32

/* ---- API: SATA drives ---- */

/* Initialize the AHCI driver and detect SATA/ATAPI devices. */
int ahci_init(void);

/* Devices the last ahci_init() found with a PHY link to a storage device
 * (attempted: an enclosure bridge is not one) and those it
 * brought up as a SATA disk or ATAPI device (usable), so one failed disk
 * beside a working one records DEGRADED. Either pointer may be NULL. */
void ahci_probe_counts(uint32_t *attempted, uint32_t *usable);

/* Pure: 1 when an atapi_read_capacity() result leaves the drive usable (0, no
 * medium, becoming ready, media changed), 0 for an I/O, sense, transport or
 * command failure. Exposed for tests. */
int atapi_capacity_rc_usable(int rc);

/* Pure: whether a failed issue leaves sense data to ask for (a task-file
 * error, -1); ATAPI_ERR_NOT_ISSUED and ATAPI_ERR_TIMEOUT do not. */
int atapi_issue_wants_sense(int issue_rc);

/* Pure: the result of a failed ATAPI command. A command refused before it
 * reached the drive keeps ATAPI_ERR_NOT_ISSUED, and one that timed out keeps
 * ATAPI_ERR_TIMEOUT (the reset lost the sense); one the drive failed takes
 * its sense code, and a sense that reports nothing wrong is still
 * ATAPI_ERR_IO, never success. Exposed for tests. */
int atapi_failure_rc(int issue_rc, int sense_rc);

/* Pure: 1 when a port's PxSSTS/PxSIG pair is a live link to a device that
 * counts as an attempted storage probe. 0 for no link, and for an enclosure
 * management bridge, which port_init skips by design. A port multiplier
 * still counts: drives sit behind it that this driver cannot reach. */
int ahci_link_is_storage_attempt(uint32_t ssts, uint32_t sig);

/* Undo port initialisation for a port that is not kept: mask its interrupts,
 * stop its engines, and drop its DMA buffers. The buffers are freed only when
 * the HBA confirms the engines stopped (or the port has no register base);
 * otherwise they are left allocated for the device. Either way the slot's
 * buffer pointers end NULL and active 0, so the slot is safe to reuse. */
void ahci_port_release(struct ahci_port *p);

/* Clear a port slot's DMA buffer pointers, freeing the allocations behind them
 * only when may_free is nonzero. Exposed for tests. */
void ahci_port_drop_buffers(struct ahci_port *p, int may_free);

/* Set up AHCI interrupts (MSI or INTx).  Must be called AFTER irq_init()
 * so that the IRQ handler table is not zeroed after registration. */
void ahci_setup_interrupts(void);

/* Enable event-based (interrupt-driven) I/O.  Must be called AFTER task_init()
 * so that yield() (INT 0x81) is handled by the scheduler.  Before this,
 * all AHCI I/O uses polling. */
void ahci_enable_events(void);

/* Read 'count' logical sectors starting at LBA into 'buffer'. */
int ahci_read(int port_idx, uint64_t lba, uint32_t count, void *buffer);

/* Write 'count' logical sectors starting at LBA from 'buffer'. */
int ahci_write(int port_idx, uint64_t lba, uint32_t count, const void *buffer);

/* Get total capacity in logical sectors for a given SATA port. */
uint64_t ahci_capacity(int port_idx);

/* Get logical sector size in bytes for a given SATA port (512 or 4096). */
uint32_t ahci_sector_size(int port_idx);

/* Check if any AHCI device was detected and initialized. */
int ahci_present(void);

/* Get number of detected SATA drives. */
int ahci_drive_count(void);

/* Have the system worker thread keep HKLM\HARDWARE\AHCI\PortN level with the ports: the
 * drive that came or went (HotPlug) and the error counts (Errors). Once, at boot. */
void ahci_start_registry_jobs(void);

/* Issue TRIM (DATA SET MANAGEMENT) for a range of sectors.
 * Notifies SSDs that deleted blocks can be erased internally. */
int ahci_trim(int port_idx, uint64_t lba, uint32_t count);

/* Write with Force Unit Access -- data committed to non-volatile media.
 * Falls back to normal write + FLUSH CACHE EXT if FUA not supported. */
int ahci_write_fua(int port_idx, uint64_t lba, uint32_t count,
                   const void *buffer);

/* Flush drive's volatile write cache (FLUSH CACHE EXT 0xEA). */
int ahci_flush(int port_idx);

/* ---- API: NCQ (Native Command Queuing) ---- */

/* Synchronous NCQ read -- falls back to DMA if NCQ not supported. */
int ahci_ncq_read(int port_idx, uint64_t lba, uint32_t count, void *buffer);

/* Synchronous NCQ write -- falls back to DMA if NCQ not supported. */
int ahci_ncq_write(int port_idx, uint64_t lba, uint32_t count,
                   const void *buffer);

/* Asynchronous NCQ submit -- returns tag (0–31) or -1 on error.
 * Callback is called from ISR context on completion. */
int ahci_submit(int port_idx, uint64_t lba, uint32_t count, void *buffer,
                int is_write, ahci_callback_t callback, void *ctx);

/* ---- API: ATAPI (optical) devices ---- */

/* Get number of detected ATAPI devices. */
int ahci_atapi_count(void);

/* Read 'count' 2048-byte sectors starting at LBA from ATAPI device. */
int ahci_atapi_read(int atapi_idx, uint64_t lba, uint32_t count, void *buffer);

/* Get total capacity in 2048-byte sectors for an ATAPI device. */
uint64_t ahci_atapi_capacity(int atapi_idx);

/* Get sector size for an ATAPI device (typically 2048). */
uint32_t ahci_atapi_sector_size(int atapi_idx);
