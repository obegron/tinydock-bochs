// Tinydock virtio-blk, one synchronous split queue. Included by wasm.cc.
// The host owns the open file. Only a bounded staging buffer crosses into JS.
EM_JS(double, td_disk_size, (), {
    return Module.tdDisk ? Module.tdDisk.size : 0;
});
EM_JS(int, td_disk_request, (int type, double offset, Bit8u *buf, int len), {
    return Module.tdDisk.request(type, offset, HEAPU8.subarray(buf >>> 0, (buf >>> 0) + len));
});
extern "C" EMSCRIPTEN_KEEPALIVE int td_block_abi() { return 1; }

class td_block_c : public bx_virtio_ctrl_c {
    static const unsigned segment = 65536;
    Bit8u data[(MAX_QUEUE_NUM - 2) * segment];
    Bit64u capacity;

    static bool ram(Bit64u addr, Bit32u len) {
        // Guest RAM continues at 4 GiB, past the PCI hole.
        Bit64u last = addr + (len ? len - 1 : 0);
        if (last < addr || !BX_MEM(0)->is_ram(addr) || !BX_MEM(0)->is_ram(last)) return false;
        if (addr < BX_PCI_HOLE_START && last >= BX_PCI_HOLE_START) return false;
        return addr >= 0x100000 || addr + len <= 0xa0000; // exclude VGA and ROM
    }

    // Copy and validate the whole chain before doing any I/O. No indirect
    // descriptors or packed rings are negotiated. Linux separates the
    // request header, payload vectors and trailing status byte.
    int request(QueueState &q, unsigned idx) {
        VIRTIODesc v[MAX_QUEUE_NUM];
        unsigned count = 0;
        for (;;) {
            if (idx >= q.num || count >= q.num) return 0;
            VIRTIODesc &d = v[count++];
            virtio_memcpy_from_ram(&d, q.desc_addr + idx * sizeof(d), sizeof(d));
            if ((d.flags & ~3) || !ram(d.addr, d.len)) return 0;
            if (!(d.flags & VRING_DESC_F_NEXT)) break;
            idx = d.next;
        }
        VIRTIODesc &last = v[count - 1];
        if (count < 2 || last.flags != VRING_DESC_F_WRITE || last.len != 1) return 0;
        Bit8u status = transfer(v, count);
        DEV_MEM_WRITE_PHYSICAL_DMA(last.addr, 1, &status);
        unsigned used = 1;
        if (!status)
            for (unsigned i = 1; i + 1 < count; ++i)
                if (v[i].flags & VRING_DESC_F_WRITE) used += v[i].len;
        return used;
    }

    Bit8u transfer(const VIRTIODesc *v, unsigned count) {
        Bit8u hdr[16];
        if (v[0].len != sizeof(hdr) || (v[0].flags & VRING_DESC_F_WRITE)) return 1;
        virtio_memcpy_from_ram(hdr, v[0].addr, sizeof(hdr));
        unsigned type = get_le32(hdr);
        if (type == 4) return count == 2 ? td_disk_request(4, 0, data, 0) : 1;
        if (type > 1) return 2; // unsupported
        Bit64u sector = get_le64(hdr + 8);
        unsigned len = 0;
        for (unsigned i = 1; i + 1 < count; ++i) {
            if (!!(v[i].flags & VRING_DESC_F_WRITE) != (type == 0) ||
                v[i].len > segment) return 1;
            len += v[i].len;
        }
        if (!len || len % 512 || sector >= capacity || len / 512 > capacity - sector) return 1;
        if (type == 0 && td_disk_request(0, sector * 512, data, len)) return 1;
        unsigned pos = 0;
        for (unsigned i = 1; i + 1 < count; ++i) {
            if (type == 0) DEV_MEM_WRITE_PHYSICAL_DMA(v[i].addr, v[i].len, data + pos);
            else virtio_memcpy_from_ram(data + pos, v[i].addr, v[i].len);
            pos += v[i].len;
        }
        return type == 1 ? td_disk_request(1, sector * 512, data, len) : 0;
    }

public:
    void init() override {
        // SIZE_MAX, SEG_MAX and FLUSH. Capacity is in 512-byte sectors.
        bx_virtio_ctrl_c::init((char *)"tdVirtioBlk", 0x1042, 0x0100, 2,
                               (1 << 1) | (1 << 2) | (1 << 9), "Virtio-blk");
        capacity = (Bit64u)td_disk_size() / 512;
        memset(config_space, 0, sizeof(config_space));
        config_space_size = 16;
        put_le64(config_space, capacity);
        put_le32(config_space + 8, segment);
        put_le32(config_space + 12, MAX_QUEUE_NUM - 2);
    }

    unsigned queue_count() const override { return 1; }

    void queue_notify(int queue_idx) override {
        QueueState &q = s.queue[0];
        if (queue_idx || !q.ready || !q.num || q.num > MAX_QUEUE_NUM ||
            !ram(q.desc_addr, q.num * sizeof(VIRTIODesc)) ||
            !ram(q.avail_addr, 6 + 2 * q.num) || !ram(q.used_addr, 6 + 8 * q.num)) return;
        Bit16u end = virtio_read16(q.avail_addr + 2);
        if ((Bit16u)(end - q.last_avail_idx) > q.num) return;
        while (q.last_avail_idx != end) {
            unsigned head = virtio_read16(q.avail_addr + 4 + 2 * (q.last_avail_idx % q.num));
            virtio_consume_desc(0, head, request(q, head));
            q.last_avail_idx++;
        }
    }
};

static td_block_c *td_block;
PLUGIN_ENTRY_FOR_MODULE(tdVirtioBlk)
{
    if (mode == PLUGIN_INIT) {
        td_block = new td_block_c();
        BX_REGISTER_DEVICE_DEVMODEL(plugin, type, td_block, "tdVirtioBlk");
    } else if (mode == PLUGIN_FINI) {
        delete td_block;
    } else if (mode == PLUGIN_PROBE) return (int)PLUGTYPE_STANDARD;
    else if (mode == PLUGIN_FLAGS) return PLUGFLAG_PCI;
    return 0;
}
