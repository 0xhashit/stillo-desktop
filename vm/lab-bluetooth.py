"""Lab Bluetooth for ./vm/check-controls: a virtual controller for BlueZ (through /dev/vhci) and an emulated
"Stillo Lab Headset" on the same simulated radio link. The headset advertises, accepts
pairing with numeric comparison and logs each step to stdout. Runs as root in the guest."""
import asyncio, sys
from bumble.controller import Controller
from bumble.core import AdvertisingData
from bumble.device import Device, DeviceConfiguration
from bumble.hci import Address
from bumble.link import LocalLink
from bumble.pairing import PairingConfig, PairingDelegate
from bumble.transport import open_transport

NAME = "Stillo Lab Headset"


def log(*parts):
    print(*parts, flush=True)


class Delegate(PairingDelegate):
    def __init__(self):
        super().__init__(io_capability=PairingDelegate.IoCapability.DISPLAY_OUTPUT_AND_YES_NO_INPUT)

    async def accept(self):
        log("ACCEPT")
        return True

    async def confirm(self, auto=False):
        log("CONFIRM")
        return True

    async def compare_numbers(self, number, digits):
        log(f"COMPARE {number:0{digits}}")
        return True

    async def display_number(self, number, digits):
        log(f"DISPLAY {number:0{digits}}")


async def main():
    link = LocalLink()
    async with await open_transport("vhci") as kernel:
        Controller("fagran-lab-host", host_source=kernel.source, host_sink=kernel.sink, link=link)
        peer = Controller("fagran-lab-headset", link=link)
        config = DeviceConfiguration(name=NAME, address=Address("F0:F1:F2:F3:F4:F5"))
        config.classic_enabled = False
        config.advertising_data = bytes(AdvertisingData([
            (AdvertisingData.FLAGS, bytes([0x06])),
            (AdvertisingData.COMPLETE_LOCAL_NAME, NAME.encode()),
            (AdvertisingData.APPEARANCE, (0x0941).to_bytes(2, "little")),  # headset
        ]))
        device = Device.from_config_with_hci(config, peer, peer)
        device.pairing_config_factory = lambda connection: PairingConfig(
            sc=True, mitm=True, bonding=True, delegate=Delegate())

        @device.on("connection")
        def connected(connection):
            log("CONNECTED", connection.peer_address)
            connection.on("disconnection", lambda reason: log("DISCONNECTED", reason))
            connection.on("pairing", lambda keys: log("PAIRED"))
            connection.on("pairing_failure", lambda reason: log("PAIRING FAILED", reason))

        await device.power_on()
        await device.start_advertising(auto_restart=True)
        log("READY")
        await asyncio.get_running_loop().create_future()


asyncio.run(main())
