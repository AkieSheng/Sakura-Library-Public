CXX := g++
CXXFLAGS := -std=c++20 -O3 -Wall -Wextra -Wno-unused-parameter -pthread
LDLIBS := -pthread -lcrypto -ljpeg -lpng -lwebp -lgif
ifdef DEPS
CPPFLAGS += -I$(DEPS)/include
LDFLAGS += -L$(DEPS)/lib
endif
ifneq (,$(filter Windows_NT,$(OS))$(findstring mingw,$(MAKE_HOST)))
LDLIBS += -lws2_32
EXE := .exe
else
CPPFLAGS += -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=2
CXXFLAGS += -fstack-protector-strong
LDFLAGS += -Wl,-z,relro,-z,now
endif

TARGET := sakura-server$(EXE)
SRCS := main.cpp crypto.cpp image_ops.cpp http_server.cpp security_shield.cpp store.cpp handlers.cpp media_routes.cpp visitor_routes.cpp user_routes.cpp admin_routes.cpp review_routes.cpp autotag_routes.cpp
OBJS := $(SRCS:.cpp=.o)

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $@ $^ $(LDFLAGS) $(LDLIBS)
	strip --strip-unneeded $@

%.o: %.cpp
	$(CXX) $(CPPFLAGS) $(CXXFLAGS) -MMD -MP -c -o $@ $<

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(TARGET)

-include $(OBJS:.o=.d)

.PHONY: all clean
