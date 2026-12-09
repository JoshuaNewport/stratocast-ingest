# Deployment

One systemd unit per daemon. Each daemon owns its own data directory under
`$SC_DATA_ROOT` (default `/srv/stratocast/data`) and refuses to start if that
directory belongs to, contains, or lies inside another daemon's directory.

```bash
sudo useradd --system --home /srv/stratocast --shell /usr/sbin/nologin stratocast
sudo install -d -o stratocast -g stratocast /srv/stratocast /srv/stratocast/data
sudo install -d /etc/stratocast
sudo install -m 0644 deploy/stratocast.env.example /etc/stratocast/stratocast.env

cmake --preset release && cmake --build --preset release
sudo cmake --install build/release --prefix /opt/stratocast

sudo install -m 0644 deploy/systemd/stratocast-*.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now stratocast-l2 stratocast-l3 stratocast-mrms
```

`stratocast-mrms.service` only applies when the MRMS target was built (it
needs ecCodes). The units run with `WorkingDirectory=/srv/stratocast`; the
Level III daemon reads and writes `level3_config.json` relative to it.
`level3_config.example.json` shows that file's format.
