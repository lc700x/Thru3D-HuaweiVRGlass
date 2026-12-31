"""hiai_private.py <in dir> <out dir> - private copies of Huawei's DDK libraries (libhiai*.so -> libt3ai*.so).

Huawei phones carry an older libhiai.so which the app process has loaded already, and its symbols win over the DDK's:
every class in namespaces hiai and ge and a few C functions, so runs fail inside the app. The copies give the libraries names of
the same length and rename those symbols (hiai:: -> t3ai:: and ge:: -> t3::, which hiai.cpp is compiled with too). Names are changed in
.dynstr in place; the SysV hash table is rebuilt for the new names and the GNU one is hidden from the loader."""
import glob
import os
import struct
import sys

# What the phone's library defines besides namespace hiai.
C_CLASHES = {b'AI_Log_Print': b'T3_Log_Print', b'HIAI_MR_GetVersion': b'T3AI_MR_GetVersion'}
DT_HASH, DT_STRTAB, DT_SYMTAB, DT_DEBUG, DT_GNU_HASH = 4, 5, 6, 21, 0x6ffffef5


def elf_hash(name):
    h = 0
    for c in name:
        h = (h << 4) + c
        h ^= (h & 0xf0000000) >> 24
        h &= 0x0fffffff
    return h


def patch(data, libraries):
    data = bytearray(data)
    assert data[:5] == b'\x7fELF\x02'
    phoff, = struct.unpack_from('<Q', data, 32)
    shoff, = struct.unpack_from('<Q', data, 40)
    phentsize, phnum, shentsize, shnum = struct.unpack_from('<HHHH', data, 54)
    loads, dynamic = [], None
    for i in range(phnum):
        kind, _, offset, vaddr, _, filesz = struct.unpack_from('<IIQQQQ', data, phoff + i * phentsize)
        if kind == 1:
            loads.append((vaddr, offset, filesz))
        elif kind == 2:
            dynamic = offset

    def at(vaddr):
        return next(vaddr - v + o for v, o, n in loads if v <= vaddr < v + n)

    tags, entry = {}, dynamic
    while True:
        tag, value = struct.unpack_from('<qQ', data, entry)
        if tag == 0:
            break
        tags[tag] = (entry, value)
        entry += 16
    strtab, symtab, table = (at(tags[t][1]) for t in (DT_STRTAB, DT_SYMTAB, DT_HASH))
    strsize = next(struct.unpack_from('<Q', data, shoff + i * shentsize + 32)[0] for i in range(shnum)
                   if struct.unpack_from('<Q', data, shoff + i * shentsize + 24)[0] == strtab)
    names = bytes(data[strtab:strtab + strsize]).split(b'\0')
    for i, name in enumerate(names):
        new = C_CLASHES.get(name, name.replace(b'4hiai', b'4t3ai'))
        for nested in (b'N', b'NK'):  # namespace ge, of the graph classes in the phone's libhiai_ir.so
            new = new.replace(nested + b'2ge', nested + b'2t3')
        if name in libraries:
            new = name.replace(b'libhiai', b'libt3ai')
        assert len(new) == len(name)
        names[i] = new
    data[strtab:strtab + strsize] = b'\0'.join(names)
    # Libraries these ones open by name at run time.
    for name in libraries:
        data = data.replace(name + b'\0', name.replace(b'libhiai', b'libt3ai') + b'\0')
    if DT_GNU_HASH in tags:
        nbucket, nchain = struct.unpack_from('<II', data, table)
        buckets, chains = [0] * nbucket, [0] * nchain
        for i in range(1, nchain):
            start, = struct.unpack_from('<I', data, symtab + 24 * i)
            name = bytes(data[strtab + start:data.index(0, strtab + start)])
            slot = elf_hash(name) % nbucket
            chains[i], buckets[slot] = buckets[slot], i
        struct.pack_into('<%dI' % (nbucket + nchain), data, table + 8, *buckets, *chains)
        struct.pack_into('<qQ', data, tags[DT_GNU_HASH][0], DT_DEBUG, 0)
    return bytes(data)


if __name__ == '__main__':
    source, out = sys.argv[1], sys.argv[2]
    paths = sorted(glob.glob(os.path.join(source, 'libhiai*.so')))
    libraries = [os.path.basename(p).encode() for p in paths]
    assert paths, source
    for path in paths:
        with open(path, 'rb') as f:
            data = patch(f.read(), libraries)
        with open(os.path.join(out, os.path.basename(path).replace('libhiai', 'libt3ai')), 'wb') as f:
            f.write(data)
