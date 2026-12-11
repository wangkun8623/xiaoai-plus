#!/usr/bin/env python
# -*- coding: utf-8 -*-
import paramiko
from deploy import enable_legacy_algs, sh
enable_legacy_algs()
c = paramiko.SSHClient(); c.set_missing_host_key_policy(paramiko.AutoAddPolicy())
c.connect('192.168.1.72', 22, username='root', password='open-xiaoai', timeout=10,
          look_for_keys=False, allow_agent=False)
print('== top 15 进程按 CPU ==')
sh(c, 'ps -o pid,rss,pcpu,comm -A --sort=-pcpu | head -16')
print('== 原厂语音相关进程 ==')
sh(c, "ps | grep -E 'rtmapp|mpas|mico_aivs|mibrain|mipns|idmruntime|miplay|xiaomi|aivs|pns' | grep -v grep")
print('== procd 服务列表 ==')
sh(c, 'ls /etc/init.d/ 2>/dev/null')
c.close()
