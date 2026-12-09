CC        := g++
LD        := g++
CC_FLAGS := -std=c++11 -O3 -g

MODULES   := exec host nvm_chip nvm_chip/flash_memory sim ssd utils
SRC_DIR   := $(addprefix src/,$(MODULES)) src
BUILD_DIR := $(addprefix build/,$(MODULES)) build

SRC       := $(foreach sdir,$(SRC_DIR),$(wildcard $(sdir)/*.cpp))
SRC       := src/main.cpp $(SRC)
OBJ       := $(patsubst src/%.cpp,build/%.o,$(SRC))
INCLUDES  := $(addprefix -I,$(SRC_DIR))

vpath %.cpp $(SRC_DIR)

define make-goal
$1/%.o: %.cpp | $1
	$(CC) $(CC_FLAGS) $(INCLUDES) -MMD -MP -c $$< -o $$@
endef

.PHONY: all checkdirs clean force-dependency-generation

all: checkdirs MQSim

MQSim: $(OBJ)
	$(LD) $^ -o $@

checkdirs: $(BUILD_DIR)

$(BUILD_DIR):
	mkdir -p $@

clean:
	rm -rf $(BUILD_DIR)
	rm -f MQSim

$(foreach bdir,$(BUILD_DIR),$(eval $(call make-goal,$(bdir))))

# Older checked-in objects do not have dependency files for the headers they used.
DEP := $(OBJ:.o=.d)
OBJECTS_WITHOUT_DEPS := $(filter-out $(patsubst %.d,%.o,$(wildcard $(DEP))),$(OBJ))
ifneq ($(strip $(OBJECTS_WITHOUT_DEPS)),)
$(OBJECTS_WITHOUT_DEPS): force-dependency-generation
endif
-include $(DEP)

build/nvm_chip/flash_memory/B47R_Latency_Model.o: src/nvm_chip/flash_memory/B47R_Read_Coefficients.inc
