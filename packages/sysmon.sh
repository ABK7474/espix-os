# sysmon.sh - Compact EspixOS system summary
echo "=== EspixOS System Monitor ==="
uname -a
uptime
free -h
df
cat /proc/net | head -n 6
