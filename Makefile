XBE_TITLE = Symphony\ Xbox\ Probe
GEN_XISO = symphony-xbox-probe.iso
SRCS = $(CURDIR)/main.c
CFLAGS += -O2 -Wall -Wextra -Wno-unused-function $(EXTRA)

include $(NXDK_DIR)/Makefile
