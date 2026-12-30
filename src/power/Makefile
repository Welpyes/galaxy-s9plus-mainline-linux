# unused PMU power domains off; memory (MIF) frequency scaling through ACPM
obj-m += s9p-pd-off.o
ifneq ($(CONFIG_S9P_MIF),y)
obj-m += s9p-mif.o
endif
