/* LinuxKPI: sin SSB (SoC Broadcom): tg3 ve siempre un PCI normal. */
#ifndef LKPI_SSB_DRIVER_GIGE_H
#define LKPI_SSB_DRIVER_GIGE_H
struct pci_dev;
static inline bool pdev_is_ssb_gige_core(struct pci_dev *pdev) { return false; }
static inline int ssb_gige_get_macaddr(struct pci_dev *pdev, u8 *macaddr) { return -ENODEV; }
static inline int ssb_gige_get_phyaddr(struct pci_dev *pdev) { return -ENODEV; }
static inline bool ssb_gige_must_flush_posted_writes(struct pci_dev *pdev) { return false; }
static inline bool ssb_gige_one_dma_at_once(struct pci_dev *pdev) { return false; }
static inline bool ssb_gige_have_roboswitch(struct pci_dev *pdev) { return false; }
static inline bool ssb_gige_is_rgmii(struct pci_dev *pdev) { return false; }
#endif
