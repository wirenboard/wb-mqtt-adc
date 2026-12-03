#!/usr/bin/env python3
import json
import os
import sys
import tempfile

SYS_CONFFILE = "/var/lib/wb-mqtt-adc/conf.d/system.conf"
DT_NODE = "/sys/firmware/devicetree/base/wirenboard/analog-inputs"
IIO_DEVICES = "/sys/bus/iio/devices"


def read_u32(path):
    """Reads the first big-endian u32 cell of a DT property, a short value is zero-padded"""
    with open(path, "rb") as f:
        return int.from_bytes(f.read(4).ljust(4, b"\0"), "big")


def read_str(path):
    """Reads the first string of a DT string property"""
    with open(path, "rb") as f:
        return f.read().split(b"\0", 1)[0].decode(errors="replace")


def find_iio_links():
    """Maps DT phandle to the iio device link"""
    links = {}
    if not os.path.isdir(IIO_DEVICES):
        return links
    for entry in sorted(os.listdir(IIO_DEVICES)):
        if not entry.startswith("iio:device"):
            continue
        device = os.path.join(IIO_DEVICES, entry)
        phandle = os.path.join(device, "of_node", "phandle")
        if os.path.isfile(phandle):
            links[read_u32(phandle)] = os.readlink(device)
    return links


def voltage_multiplier(r1, r2):
    """(r1 + r2) / r2 truncated to 5 decimal places"""
    q = (r1 + r2) * 100000 // r2
    if q % 100000 == 0:
        return q // 100000
    return q / 100000


def make_channel(path, iio_links):
    def prop(name):
        return os.path.join(path, name)

    match_iio = ""
    if os.path.exists(prop("iio-device")):
        match_iio = iio_links.get(read_u32(prop("iio-device")), "")

    channel = {
        "match_iio": match_iio,
        "id": os.path.basename(path),
        "channel_number": (
            read_str(prop("iio-channel-name")) if os.path.exists(prop("iio-channel-name")) else "voltage0"
        ),
        "voltage_multiplier": 1,
    }
    if os.path.exists(prop("divider-r1-ohms")):
        channel["voltage_multiplier"] = voltage_multiplier(
            read_u32(prop("divider-r1-ohms")), read_u32(prop("divider-r2-ohms"))
        )
    for dt_name, key in (("averaging-window", "averaging_window"), ("decimal-places", "decimal_places")):
        if os.path.exists(prop(dt_name)):
            channel[key] = read_u32(prop(dt_name))
    return channel


def sort_order(path):
    order = os.path.join(path, "sort-order")
    return read_u32(order) if os.path.exists(order) else 0


def write_atomically(path, content):
    with tempfile.NamedTemporaryFile(
        "w", encoding="utf-8", dir=os.path.dirname(path), prefix=".system-", suffix=".tmp", delete=False
    ) as f:
        tmp = f.name
        try:
            f.write(content)
            f.flush()
            os.fsync(f.fileno())
            os.chmod(tmp, 0o644)
        except BaseException:
            os.unlink(tmp)
            raise
    os.replace(tmp, path)


def main():
    if not os.path.isdir(DT_NODE):
        print(f"{DT_NODE} is missing")
        return 0

    iio_links = find_iio_links()
    nodes = [os.path.join(DT_NODE, n) for n in sorted(os.listdir(DT_NODE))]
    nodes = [n for n in nodes if os.path.isdir(n)]
    channels = [make_channel(n, iio_links) for n in sorted(nodes, key=sort_order)]

    write_atomically(
        SYS_CONFFILE, json.dumps({"iio_channels": channels}, indent=2, ensure_ascii=False) + "\n"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
