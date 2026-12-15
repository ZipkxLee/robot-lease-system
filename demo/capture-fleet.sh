#!/bin/sh
exec /usr/bin/timeout --preserve-status --signal=INT 5 \
  /usr/bin/tcpdump -i lo -p -nn -tt -q -l -c 100 -s 96 'tcp port 17077'
