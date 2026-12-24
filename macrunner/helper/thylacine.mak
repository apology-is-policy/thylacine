# The devices of the Mac app's machine, for QEMU's --without-default-devices: what ARM_VIRT selects,
# and the virtio devices the app's command line names (macrunner/app/src/vm.rs).
CONFIG_ARM_VIRT=y
CONFIG_VIRTIO_PCI=y
CONFIG_VIRTIO_BLK=y
CONFIG_VIRTIO_GPU=y
CONFIG_VIRTIO_INPUT=y
CONFIG_VIRTIO_NET=y
CONFIG_VIRTIO_RNG=y
CONFIG_VIRTIO_SERIAL=y
CONFIG_VIRTIO_SND=y
