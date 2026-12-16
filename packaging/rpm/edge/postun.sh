# The confide-edge user is kept (files the admin added may belong to it).
if [ -d /run/systemd/system ]; then
  systemctl daemon-reload || :
  if [ "$1" -ge 1 ]; then
    systemctl try-restart confide-edge.service || :
  fi
fi
exit 0
