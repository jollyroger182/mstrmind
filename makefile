# ----------------------------
# Makefile Options
# ----------------------------

NAME = MSTRMIND
DESCRIPTION = "mastermind"
COMPRESSED = NO
ARCHIVED = YES

CFLAGS = -Wall -Wextra -Oz
CXXFLAGS = -Wall -Wextra -Oz

# ----------------------------

include $(shell cedev-config --makefile)
