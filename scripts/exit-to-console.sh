#!/bin/sh
systemctl stop macintosh.service
sleep 0.5
systemctl start xo1-console.service
