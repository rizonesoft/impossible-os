/* ============================================================================
 * virtio.h -- VirtIO PCI modern transport
 *
 * Implements split virtqueues over PCI MMIO (modern interface).
 * QEMU virtio-tablet-pci uses device ID 0x1052 (modern, non-transitional)
 * which requires PCI capability-based configuration.
 *
 * References:
 *   - VirtIO spec 1.1 §4.1 (Virtio Over PCI Bus)
 *   - VirtIO spec 1.1 §2.6 (Split Virtqueues)
 * ============================================================================ */

#pragma once

#include "kernel/types.h"

/* ---- MMIO read/write helpers ---- */
static inline uint8_t mmio_read8(volatile uint8_t *addr) { return *addr; }
static inline uint16_t mmio_read16(volatile uint16_t *addr) { return *addr; }
static inline uint32_t mmio_read32(volatile uint32_t *addr) { return *addr; }
static inline void mmio_write8(volatile uint8_t *addr, uint8_t v) { *addr = v; }
static inline void mmio_write16(volatile uint16_t *addr, uint16_t v) { *addr = v; }
static inline void mmio_write32(volatile uint32_t *addr, uint32_t v) { *addr = v; }
static inline void mmio_write64(volatile uint8_t *base, uint32_t off, uint64_t val) {
    volatile uint32_t *lo = (volatile uint32_t *)(base + off);
    volatile uint32_t *hi = (volatile uint32_t *)(base + off + 4);
    *lo = (uint32_t)(val & 0xFFFFFFFF);
    *hi = (uint32_t)(val >> 32);
}

/* ---- VirtIO PCI vendor/device IDs ---- */
#define VIRTIO_PCI_VENDOR       0x1AF4
#define VIRTIO_PCI_DEV_INPUT    0x1052  /* modern: 0x1040 + 18 (input) */

/* ---- VirtIO PCI capability types ---- */
#define VIRTIO_PCI_CAP_COMMON_CFG   1  /* Common configuration */
#define VIRTIO_PCI_CAP_NOTIFY_CFG   2  /* Notifications */
#define VIRTIO_PCI_CAP_ISR_CFG      3  /* ISR access */
#define VIRTIO_PCI_CAP_DEVICE_CFG   4  /* Device-specific config */
#define VIRTIO_PCI_CAP_PCI_CFG      5  /* PCI config access */

/* PCI capability ID for vendor-specific (VirtIO uses this) */
#define PCI_CAP_ID_VENDOR       0x09

/* PCI capability ID for MSI-X */
#define PCI_CAP_ID_MSIX         0x11

/* MSI-X table entry (16 bytes, naturally aligned) */
struct msix_table_entry {
    uint32_t msg_addr_lo;   /* Message Address (lower 32 bits) */
    uint32_t msg_addr_hi;   /* Message Address (upper 32 bits) */
    uint32_t msg_data;      /* Message Data (IDT vector) */
    uint32_t vector_ctrl;   /* 0 = unmasked, 1 = masked */
} __attribute__((packed));

/* ---- VirtIO common configuration registers (MMIO offsets) ---- */
/* These are offsets within the common config MMIO region */
#define VIRTIO_COMMON_DFSELECT       0x00  /* 32-bit: device feature select */
#define VIRTIO_COMMON_DF             0x04  /* 32-bit: device feature bits */
#define VIRTIO_COMMON_GFSELECT       0x08  /* 32-bit: driver feature select */
#define VIRTIO_COMMON_GF             0x0C  /* 32-bit: driver feature bits */
#define VIRTIO_COMMON_MSIX_CONFIG    0x10  /* 16-bit: MSI-X config vector */
#define VIRTIO_COMMON_NUM_QUEUES     0x12  /* 16-bit: number of queues */
#define VIRTIO_COMMON_STATUS         0x14  /* 8-bit: device status */
#define VIRTIO_COMMON_CFGGEN         0x15  /* 8-bit: config generation */
#define VIRTIO_COMMON_Q_SELECT       0x16  /* 16-bit: queue select */
#define VIRTIO_COMMON_Q_SIZE         0x18  /* 16-bit: queue size */
#define VIRTIO_COMMON_Q_MSIX_VECTOR  0x1A  /* 16-bit: queue MSI-X vector */
#define VIRTIO_COMMON_Q_ENABLE       0x1C  /* 16-bit: queue enable */
#define VIRTIO_COMMON_Q_NOTIFY_OFF   0x1E  /* 16-bit: queue notify offset */
#define VIRTIO_COMMON_Q_DESC         0x20  /* 64-bit: descriptor table addr */
#define VIRTIO_COMMON_Q_AVAIL        0x28  /* 64-bit: avail ring addr */
#define VIRTIO_COMMON_Q_USED         0x30  /* 64-bit: used ring addr */
#define VIRTIO_COMMON_Q_NOTIFY_DATA  0x38  /* 16-bit: queue notification data */
#define VIRTIO_COMMON_Q_RESET        0x3A  /* 16-bit: queue reset (VirtIO 1.2 4.1.4.3) */

/* ---- VirtIO device status bits ---- */
#define VIRTIO_STATUS_ACKNOWLEDGE       0x01
#define VIRTIO_STATUS_DRIVER            0x02
#define VIRTIO_STATUS_DRIVER_OK         0x04
#define VIRTIO_STATUS_FEATURES_OK       0x08
#define VIRTIO_STATUS_DEVICE_NEEDS_RESET 0x40
#define VIRTIO_STATUS_FAILED            0x80

/* ---- VirtIO ISR status register bits (§4.1.4.5) ---- */
#define VIRTIO_PCI_ISR_QUEUE   0x01  /* Queue interrupt pending */
#define VIRTIO_PCI_ISR_CONFIG  0x02  /* Device configuration changed */

/* ---- VirtIO transport feature bits ---- */
#define VIRTIO_F_IN_ORDER 35 /* Device uses buffers in order (.7) */
#define VIRTIO_F_RING_PACKED 34 /* Packed virtqueue format */
#define VIRTIO_F_NOTIFICATION_DATA 38 /* Notification carries extra data (.25) */
#define VIRTIO_F_RING_RESET        40    /* Per-queue reset (VirtIO 1.2+) */

/* ---- Virtqueue descriptor flags ---- */
#define VIRTQ_DESC_F_NEXT      0x01  /* Descriptor continues via 'next' */
#define VIRTQ_DESC_F_WRITE     0x02  /* Device writes (vs reads) */
#define VIRTQ_DESC_F_INDIRECT  0x04  /* Buffer contains indirect desc table */

/* ---- Virtqueue ring flags ---- */
#define VIRTQ_AVAIL_F_NO_INTERRUPT 0x01  /* Driver: don't interrupt me */
#define VIRTQ_USED_F_NO_NOTIFY     0x01  /* Device: don't notify me */

/* ---- Event index access macros ---- */
/* used_event: avail->ring[queue_size] (driver tells device: interrupt at this used_idx) */
#define virtq_used_event(vq)  ((vq)->avail->ring[(vq)->size])
/* avail_event: *(uint16_t*)&used->ring[queue_size] (device tells driver: notify at this avail_idx) */
#define virtq_avail_event(vq) (*(volatile uint16_t *)&(vq)->used->ring[(vq)->size])

/* ---- Virtqueue structures (split virtqueue layout) ---- */

/* Single descriptor in the descriptor table */
struct virtq_desc {
    uint64_t addr;     /* Physical address of the buffer */
    uint32_t len;      /* Length of the buffer */
    uint16_t flags;    /* VIRTQ_DESC_F_* */
    uint16_t next;     /* Next descriptor index if NEXT flag set */
} __attribute__((packed));

/* Available ring (driver → device) */
struct virtq_avail {
    uint16_t flags;
    uint16_t idx;       /* Next index the driver will write to */
    uint16_t ring[];    /* Array of descriptor chain heads */
} __attribute__((packed));

/* Used ring element */
struct virtq_used_elem {
    uint32_t id;        /* Index of the descriptor chain head */
    uint32_t len;       /* Total bytes written by device */
} __attribute__((packed));

/* Used ring (device → driver) */
struct virtq_used {
    uint16_t flags;
    uint16_t idx;       /* Next index the device will write to */
    struct virtq_used_elem ring[];
} __attribute__((packed));

/* ---- Packed Virtqueue structures (VirtIO 1.1 §2.7) ---- */

/* Packed descriptor flags */
#define PVIRTQ_DESC_F_NEXT      0x01  /* Continues via next descriptor */
#define PVIRTQ_DESC_F_WRITE     0x02  /* Device writes (vs reads) */
#define PVIRTQ_DESC_F_INDIRECT  0x04  /* Indirect descriptor table */
#define PVIRTQ_DESC_F_AVAIL     (1u << 7)   /* Availability bit */
#define PVIRTQ_DESC_F_USED      (1u << 15)  /* Used bit */

/* Packed descriptor (16 bytes each, single unified ring) */
struct pvirtq_desc {
    uint64_t addr;     /* Physical address of the buffer */
    uint32_t len;      /* Length of the buffer */
    uint16_t id;       /* Descriptor ID (buffer identifier) */
    uint16_t flags;    /* PVIRTQ_DESC_F_* with AVAIL/USED bits */
} __attribute__((packed));

/* Packed event suppression structure (replaces avail/used ring flags) */
struct pvirtq_event_suppress {
    uint16_t desc;     /* Descriptor ring change event offset */
    uint16_t flags;    /* 0=enable, 1=disable, 2=desc-triggered */
} __attribute__((packed));

/* ---- VirtIO PCI modern device state ---- */

#define VIRTIO_PCI_BARS 6u

struct virtio_bar {
    uint64_t base;
    uint64_t size;                  /* 0 = not probed, or not usable */
};

/* Holds MMIO base addresses for each config region */
struct virtio_pci_dev {
    volatile uint8_t *common_cfg;   /* Mapped common config region */
    uint64_t notify_phys;           /* Notification block, mapped a page at a time */
    uint64_t notify_page;           /* The page mapped last, and where */
    volatile uint8_t *notify_va;
    volatile uint8_t *isr_cfg;      /* Mapped ISR region */
    volatile uint8_t *device_cfg;   /* Mapped device-specific config */
    uint32_t notify_off_multiplier; /* Bytes per queue notification offset */
    uint32_t common_len;            /* Bytes mapped at each block */
    uint32_t notify_len;            /* Bytes in the notification block */
    uint32_t device_len;
    uint32_t msix_table;            /* MSI-X table word: BAR in bits 2:0, the rest its offset */
    uint16_t msix_size;             /* MSI-X table entries; 0 = no capability */
    uint8_t  msix_cap;              /* MSI-X capability offset */
    uint8_t  notify_width;          /* Bytes a queue is rung with: 4 with F_NOTIF_DATA, else 2 */
    struct virtio_bar bars[VIRTIO_PCI_BARS];
};

/* The fewest device-configuration bytes worth mapping: a block device's
 * capacity field. */
#define VIRTIO_DEVICE_CFG_MIN 8u

/* Complete virtqueue state */
struct virtqueue {
    uint16_t            size;       /* Number of descriptors */
    uint16_t            free_head;  /* Head of free descriptor list */
    uint16_t            last_used;  /* Last used ring index we processed */
    uint16_t            num_free;   /* Number of free descriptors */
    volatile uint8_t   *notify;     /* Its notify register */
    struct virtq_desc  *desc;       /* Descriptor table */
    struct virtq_avail *avail;      /* Available ring */
    struct virtq_used  *used;       /* Used ring */
    uint16_t            notify_off; /* Queue notify offset from device */
    struct virtio_pci_dev *dev;     /* Parent device (for notifications) */
    uint16_t            queue_idx;  /* Queue index (0, 1, ...) */
    uint8_t             event_idx;  /* EVENT_IDX negotiated (suppress notifications) */
    uint8_t             notify_data; /* NOTIFICATION_DATA negotiated (32-bit kick) */
};

/* ---- API ---- */

/* Discover VirtIO PCI capabilities and set up MMIO pointers.
 * pci_bus/dev/func identify the device. Returns 0 on success. */
int virtio_pci_init(struct virtio_pci_dev *dev,
                    uint8_t bus, uint8_t pci_dev, uint8_t func);

/* The `width`-byte notify register of a queue whose device-reported offset is
 * notify_off, mapped; NULL when it lies outside the notify block or cannot be
 * mapped. */
volatile uint8_t *virtio_notify_reg(struct virtio_pci_dev *dev, uint16_t notify_off, uint32_t width);

/* Stop the function's DMA: bus mastering off, then a status reset. 1 when it
 * is certain no request follows; 0 when the caller must leave every frame the
 * device was given alone. */
/* Ask the device to reset. Returns 1 once it says it has, 0 when it does not. */
int virtio_reset(struct virtio_pci_dev *dev);
int virtio_pci_stop(struct virtio_pci_dev *dev, uint8_t bus, uint8_t pci_dev, uint8_t func);

/* Give a queue's ring back; nothing for a queue that has none. Only after
 * virtio_pci_stop() returned 1. */
void virtq_free(struct virtqueue *vq);

#ifdef KERNEL_TESTS
uint8_t virtio_test_cap_next(const uint8_t *cfg, uint8_t at, uint32_t *steps);
uint64_t virtio_test_bar_size(uint32_t lo, uint32_t hi, int is64);
int virtio_test_notify_at(const struct virtio_pci_dev *dev, uint16_t off, uint32_t width, uint64_t *at);
int virtio_test_dma_stopped(uint16_t cmd, uint8_t status);
int virtio_test_bar_is_upper(const uint32_t *lo, uint8_t bar);
int virtio_test_bar_holds(uint64_t size, uint64_t offset, uint64_t len);
#endif

/* Initialize a virtqueue for a given device and queue index.
 * Returns 0 on success, -1 on failure. */
int virtq_init(struct virtqueue *vq, struct virtio_pci_dev *dev,
               uint16_t queue_idx);

/* Add a single write-only buffer to the virtqueue (for device to fill).
 * Returns the descriptor index, or -1 if no free descriptors. */
int virtq_add_buf(struct virtqueue *vq, void *buf, uint32_t len,
                  uint16_t flags);

/* Notify the device that new buffers are available in the given queue. */
void virtq_kick(struct virtqueue *vq);

/* Check if there are completed buffers in the used ring.
 * Returns the descriptor index and sets *len, or -1 if empty. */
int virtq_get_buf(struct virtqueue *vq, uint32_t *len);

/* Free a descriptor back to the free list. */
void virtq_free_desc(struct virtqueue *vq, uint16_t idx);

/* Read/write device status via common config MMIO */
uint8_t virtio_get_status(struct virtio_pci_dev *dev);
void    virtio_set_status(struct virtio_pci_dev *dev, uint8_t status);

/* Read config_generation counter (for atomic device config reads) */
uint8_t virtio_read_config_generation(struct virtio_pci_dev *dev);

/* Reset a single virtqueue without resetting the entire device.
 * Requires VIRTIO_F_RING_RESET (bit 40) to be negotiated.
 * Frees old ring memory, reallocates fresh desc/avail/used, and re-enables.
 * Returns 0 on success, -1 on failure. */
int virtio_queue_reset(struct virtqueue *vq);

/* Read ISR status (clears interrupt) */
uint8_t virtio_read_isr(struct virtio_pci_dev *dev);

/* Set up MSI-X interrupts for a VirtIO PCI device.
 * Allocates IDT vectors, programs MSI-X table entries, assigns vectors
 * to virtqueues and config changes in common_cfg, and enables MSI-X.
 * queue_vector/config_vector: filled with allocated IDT vector numbers.
 * Returns 0 on success, -1 on failure. */
int virtio_pci_setup_msix(struct virtio_pci_dev *dev,
                          uint8_t bus, uint8_t pci_dev, uint8_t func,
                          uint8_t *queue_vector, uint8_t *config_vector);

/* Set up MSI-X for multi-queue: allocates num_queues IDT vectors for
 * queues + 1 for config changes. Fills queue_vectors[0..nq-1] and
 * config_vector. Returns 0 on success, -1 on failure. */
int virtio_pci_setup_msix_multi(struct virtio_pci_dev *dev,
                                uint8_t bus, uint8_t pci_dev, uint8_t func,
                                uint16_t num_queues,
                                uint8_t *queue_vectors, uint8_t *config_vector);
