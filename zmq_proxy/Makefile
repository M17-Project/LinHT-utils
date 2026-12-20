# SPDX-License-Identifier: GPL-3.0-or-later
all:
	gcc -Wall -Wextra -O2 main.c -o linht-zmq-proxy -lzmq -lasound -lm

install:
	systemctl stop linht-zmq-proxy
	cp linht-zmq-proxy /usr/bin
	systemctl start linht-zmq-proxy
