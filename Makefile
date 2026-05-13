CXX = g++
CXXFLAGS = -Wall -Wextra -pedantic -std=c++11
TARGET = ttt_server
OBJS = server.o

all: $(TARGET)

$(TARGET): $(OBJS)
	$(CXX) $(CXXFLAGS) -o $(TARGET) $(OBJS)

server.o: server.cpp
	$(CXX) $(CXXFLAGS) -c server.cpp

clean:
	rm -f $(TARGET) $(OBJS)

.PHONY: all clean
