obj-m += lcd_print_driver.o
KDIR := /home/studentas/linux 
ARCH := arm
CROSS_COMPILE := armv8-rpi3-linux-gnueabihf-

all:
	make -C $(KDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) M=$(PWD) modules

clean:
	make -C $(KDIR) ARCH=$(ARCH) CROSS_COMPILE=$(CROSS_COMPILE) M=$(PWD)  clean
