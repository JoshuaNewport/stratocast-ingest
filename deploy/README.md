# Deployment

One systemd unit per daemon. Each daemon owns its own data directory under
`$SC_DATA_ROOT` (default `/srv/stratoform/data`) and refuses to start if that
directory belongs to, contains, or lies inside another daemon's directory.

```bash
sudo useradd --system --home /srv/stratoform --shell /usr/sbin/nologin stratoform
sudo install -d -o stratoform -g stratoform /srv/stratoform /srv/stratoform/data
sudo install -d /etc/stratoform
sudo install -m 0644 deploy/stratoform.env.example /etc/stratoform/stratoform.env

cmake --preset release && cmake --build --preset release
sudo cmake --install build/release --prefix /opt/stratoform

sudo install -m 0644 deploy/systemd/stratoform-*.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now stratoform-l2 stratoform-l3 stratoform-mrms
```

`stratoform-mrms.service` only applies when the MRMS target was built (it
needs ecCodes). The units run with `WorkingDirectory=/srv/stratoform`; the
Level III daemon reads and writes `level3_config.json` relative to it.
`level3_config.example.json` shows that file's format.
