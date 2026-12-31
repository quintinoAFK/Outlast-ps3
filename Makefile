TITLE     = outlast-ps3
APPID     = OUTL00001
CONTENTID = UP0001-OUTL00001_00-0000000000000000

include $(PSL1GHT)/ppu_rules

OBJS = source/main.o

CFLAGS  += -O2 -Wall -I$(PSL1GHT)/ppu/include
LDFLAGS += -L$(PSL1GHT)/ppu/lib
LIBS     = -lrsx -lgcm_sys -lio -lsysutil -lrt -llv2 -lm

$(TITLE).self: $(OBJS)
	$(CC) $(LDFLAGS) -o $@ $(OBJS) $(LIBS)
	$(SELF) $@

$(TITLE).pkg: $(TITLE).self
	$(PKG) --contentid $(CONTENTID) $@ $<

pkg: $(TITLE).pkg

clean:
	rm -f $(OBJS) $(TITLE).self $(TITLE).pkg

.PHONY: pkg clean
