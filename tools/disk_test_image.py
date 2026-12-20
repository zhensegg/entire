"""Add a FAT32 test partition to a temporary copy of the Ext2 boot image."""

import re
import shutil
import struct
import subprocess
import tempfile
from contextlib import contextmanager
from pathlib import Path


def check_disk_image(image, fat_partition, fat_offset):
    with open(image, "rb") as source, fat_partition.open("wb") as target:
        source.seek(fat_offset)
        shutil.copyfileobj(source, target)
    for command in (["e2fsck", "-fn", image], ["fsck.fat", "-n", str(fat_partition)]):
        result = subprocess.run(command, capture_output=True, text=True)
        if result.returncode:
            raise RuntimeError(f"{command[0]} reported filesystem errors:\n"
                               f"{result.stdout}{result.stderr}")
    print("EXT2_AND_FAT32_FSCK_OK", flush=True)


def fat_space_info(fat):
    with fat.open("rb") as source:
        bpb = source.read(512)
        sector_bytes = struct.unpack_from("<H", bpb, 11)[0]
        info_sector = struct.unpack_from("<H", bpb, 48)[0]
        source.seek(sector_bytes * info_sector + 488)
        return sector_bytes * bpb[13], struct.unpack("<I", source.read(4))[0]


def disk_options(path, transport, options=""):
    backend = f"file={path},format=raw{options}"
    if transport == "ata":
        return ["-drive", backend + ",if=ide"]
    if transport == "nvme":
        return ["-drive", backend + ",if=none,id=entire_disk",
                "-device", "nvme,drive=entire_disk,serial=EntireTest,logical_block_size=512"]
    raise ValueError(f"unknown disk transport {transport}")


@contextmanager
def disk_test_image(image, write_faults=False, *, slow=False, outage=False, transport="ata"):
    if (slow or outage) and transport != "ata":
        raise ValueError("the timeout tests require the ATA monitor commands")
    with tempfile.TemporaryDirectory(prefix="entire-disks-") as work:
        boot = Path(work) / "entire.img"
        fat = Path(work) / "fat32.img"
        shutil.copyfile(image, boot)
        with fat.open("wb") as disk:
            disk.truncate(64 * 1024 * 1024)
        subprocess.run(["mformat", "-i", str(fat), "-F", "::"], check=True)
        if slow:
            # Start with allocated files, then force both drivers to extend them.
            seed = Path(work) / "seed"
            seed.write_bytes(b"A")
            subprocess.run(["e2cp", seed, f"{boot}:/slow.bin"], check=True)
            subprocess.run(["mcopy", "-i", fat, seed, "::slow.bin"], check=True)
            cluster_bytes, free_before = fat_space_info(fat)
        if outage:
            fixture = Path(work) / "outage"
            fixture.write_bytes(b"A" * 1024)
            subprocess.run(["e2cp", fixture, f"{boot}:/outage.bin"], check=True)
            subprocess.run(["mcopy", "-i", fat, fixture, "::outage.bin"], check=True)
        fault_sectors = []
        if write_faults:
            shadow = subprocess.check_output(["e2cp", f"{boot}:/etc/shadow", "-"])
            fixture = Path(work) / "fixture"
            fixture.write_bytes(b"A" * 2048)
            subprocess.run(["debugfs", "-w", "-R", f"write {fixture} /fault.bin", str(boot)],
                           check=True, stdout=subprocess.DEVNULL)
            block = subprocess.check_output(
                ["debugfs", "-R", "bmap /fault.bin 1", str(boot)], text=True
            )
            fault_sectors.append(int(block.strip()) * 2)
            small = Path(work) / "small"
            small.write_bytes(b"A")
            subprocess.run(["debugfs", "-w", "-R", f"write {small} /size.bin", str(boot)],
                           check=True, stdout=subprocess.DEVNULL)
            mapping = subprocess.check_output(
                ["debugfs", "-R", "imap /size.bin", str(boot)], text=True
            )
            block_number, inode_offset = re.search(
                r"located at block (\d+), offset (0x[0-9a-fA-F]+)", mapping
            ).groups()
            fault_sectors.append(int(block_number) * 2 + int(inode_offset, 16) // 512)
            mapping = subprocess.check_output(
                ["debugfs", "-R", "imap /etc/shadow", str(boot)], text=True
            )
            block_number, inode_offset = re.search(
                r"located at block (\d+), offset (0x[0-9a-fA-F]+)", mapping
            ).groups()
            fault_sectors.append(int(block_number) * 2 + int(inode_offset, 16) // 512)
            subprocess.run(["mcopy", "-i", str(fat), str(fixture), "::fault.bin"], check=True)
            subprocess.run(["mcopy", "-i", str(fat), str(small), "::size.bin"], check=True)
            neighbor = Path(work) / "neighbor"
            neighbor.write_bytes(bytes((i * 13 + (i >> 8)) % 251 for i in range(4099)))
            subprocess.run(["debugfs", "-w", "-R", f"write {neighbor} /neighbor.bin", str(boot)],
                           check=True, stdout=subprocess.DEVNULL)
            subprocess.run(["mcopy", "-i", str(fat), str(neighbor), "::neighbor.bin"], check=True)
            chain = subprocess.check_output(["mshowfat", "-i", str(fat), "::fault.bin"], text=True)
            first = int(re.search(r"<(\d+)", chain).group(1))
            # The fixture occupies consecutive clusters in the freshly formatted image.
            with fat.open("rb") as partition:
                bpb = partition.read(512)
            cluster_sectors = bpb[13]
            reserved = struct.unpack_from("<H", bpb, 14)[0]
            fat_length = struct.unpack_from("<I", bpb, 36)[0]
            data_start = boot.stat().st_size // 512 + reserved + bpb[16] * fat_length
            root = struct.unpack_from("<I", bpb, 44)[0]
            fault_sectors.append(data_start + (first - 2) * cluster_sectors + 2)
            fault_sectors.append(data_start + (root - 2) * cluster_sectors)

        with boot.open("r+b") as disk, fat.open("rb") as partition:
            offset = disk.seek(0, 2)
            shutil.copyfileobj(partition, disk)
            disk.seek(446)
            disk.write(struct.pack("<B3sB3sII", 0, bytes(3), 0x0C, bytes(3),
                                   offset // 512, fat.stat().st_size // 512))
            disk.seek(510)
            disk.write(b"\x55\xaa")
        # Tell QEMU the format explicitly so writable tests and remounts
        # exercise the same disk semantics as the release launcher.
        path = str(boot).replace(",", ",,")
        drive = disk_options(path, transport)

        def verify(*, recovered=False):
            check_disk_image(str(boot), fat, offset)
            if outage:
                ext_data = subprocess.check_output(["e2cp", f"{boot}:/outage.bin", "-"])
                fat_copy = Path(work) / "fat-copy"
                subprocess.run(["mcopy", "-o", "-i", fat, "::outage.bin", fat_copy], check=True)
                if ext_data != fixture.read_bytes() or fat_copy.read_bytes() != ext_data:
                    raise RuntimeError("disk outage changed file contents")
                print("OUTAGE_FILES_OK", flush=True)
            if slow:
                expected = bytes(1 + i % 251 for i in range(2048 + 19))
                ext_data = subprocess.check_output(["e2cp", f"{boot}:/slow.bin", "-"])
                fat_copy = Path(work) / "fat-copy"
                subprocess.run(["mcopy", "-o", "-i", fat, "::slow.bin", fat_copy], check=True)
                ext_expected = b"E" + expected[1:] if recovered else expected
                fat_expected = b"F" + expected[1:] if recovered else expected
                if ext_data != ext_expected or fat_copy.read_bytes() != fat_expected:
                    raise RuntimeError("delayed write did not persist the complete payload")
                _, free_after = fat_space_info(fat)
                added = (len(expected) - 1) // cluster_bytes
                if free_before != 0xffffffff and free_after != free_before - added:
                    raise RuntimeError("FAT32 FSInfo count did not track file growth")
                print("SLOW_DISK_PERSISTENCE_OK", flush=True)
            if write_faults:
                if subprocess.check_output(["e2cp", f"{boot}:/etc/shadow", "-"]) != shadow:
                    raise RuntimeError("shadow database changed after an injected disk fault")
                print("SHADOW_UNCHANGED_OK", flush=True)

        if outage:
            # Boot is read-only. The first write is the guest's fault trigger.
            # From then on blkdebug rejects all reads and writes at every LBA.
            config = Path(work) / "outage.conf"
            config.write_text(
                '[set-state]\nevent = "write_aio"\nstate = "1"\nnew_state = "2"\n'
                '[inject-error]\nevent = "write_aio"\niotype = "write"\n'
                'errno = "5"\nimmediately = "on"\n'
                '[inject-error]\nevent = "read_aio"\nstate = "2"\niotype = "read"\n'
                'errno = "5"\nimmediately = "on"\n'
            )
            config_path = str(config).replace(",", ",,")
            failed = ["-drive", f"file=blkdebug:{config_path}:{path},format=raw,if=ide,"
                      "rerror=report,werror=report"]
            yield (["-drive", drive[1] + ",id=outage"], failed, verify)
        elif slow:
            # First allow steady progress, then stall the second sector past
            # the ATA deadline on a fresh boot. Neither run injects errors.
            delayed = ["-drive", drive[1] + ",throttling.iops-write=8"]
            stalled = ["-drive", drive[1] + ",id=slowdrive,throttling.bps-write=64"]
            yield (delayed, stalled, verify)
        elif write_faults:
            config = Path(work) / "write-faults.conf"
            config.write_text("".join(
                f'[inject-error]\nevent = "write_aio"\nsector = "{sector}"\n'
                'iotype = "write"\nerrno = "5"\nimmediately = "on"\n'
                for sector in fault_sectors
            ))
            config_path = str(config).replace(",", ",,")
            fault_drive = disk_options(f"blkdebug:{config_path}:{path}", transport, ",werror=report")
            yield (fault_drive, drive, verify)
        else:
            yield (drive, None, verify)
