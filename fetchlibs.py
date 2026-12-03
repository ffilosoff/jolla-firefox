"""Fetch missing shared libraries for a binary from Debian trixie (arm64) without root.

python3 ~/opt/fetchlibs.py <libdir> <binary-or-lib> [...]

Loop: ldd every target (+ already fetched libs) with LD_LIBRARY_PATH=<libdir>,
map each "not found" soname to a Debian package, download the .deb, unpack only
its shared libraries (and small data dirs GTK needs) into <libdir>. Libraries the
system already has are taken from the system (glib, cairo, pango, ...).
"""
import io, lzma, os, re, subprocess, sys, tarfile, urllib.request

MIRROR = "https://deb.debian.org/debian/"
INDEX = MIRROR + "dists/trixie/main/binary-arm64/Packages.xz"
CACHE = os.path.expanduser("~/opt/dl/debian")

# sonames whose package name does not follow the usual rule
OVERRIDE = {
    "libatk-1.0.so.0": "libatk1.0-0t64",
    "libatk-bridge-2.0.so.0": "libatk-bridge2.0-0t64",
    "libatspi.so.0": "libatspi2.0-0t64",
    "libgdk-3.so.0": "libgtk-3-0t64",
    "libgtk-3.so.0": "libgtk-3-0t64",
    "libgdk_pixbuf-2.0.so.0": "libgdk-pixbuf-2.0-0",
    "libX11-xcb.so.1": "libx11-xcb1",
    "libcups.so.2": "libcups2t64",
    "libepoxy.so.0": "libepoxy0",
    "libwayland-cursor.so.0": "libwayland-cursor0",
    "libwayland-egl.so.1": "libwayland-egl1",
    "libcloudproviders.so.0": "libcloudproviders0",
    "libtinysparql-3.0.so.0": "libtinysparql-3.0-0",
    "libjpeg.so.62": "libjpeg62-turbo",
    "libtiff.so.6": "libtiff6",
    "libavahi-common.so.3": "libavahi-common3",
    "libavahi-client.so.3": "libavahi-client3",
    "libgnutls.so.30": "libgnutls30t64",
    "libgssapi_krb5.so.2": "libgssapi-krb5-2",
    "libkrb5.so.3": "libkrb5-3",
    "libk5crypto.so.3": "libk5crypto3",
    "libkrb5support.so.0": "libkrb5support0",
    "libcom_err.so.2": "libcom-err2",
    "libkeyutils.so.1": "libkeyutils1",
    "libnettle.so.8": "libnettle8t64",
    "libhogweed.so.6": "libhogweed6t64",
    "libp11-kit.so.0": "libp11-kit0",
    "libtasn1.so.6": "libtasn1-6",
    "libidn2.so.0": "libidn2-0",
    "libunistring.so.5": "libunistring5",
    "libgmp.so.10": "libgmp10",
    "libdeflate.so.0": "libdeflate0",
    "libjbig.so.0": "libjbig0",
    "libLerc.so.4": "liblerc4",
    "libwebp.so.7": "libwebp7",
    "libsharpyuv.so.0": "libsharpyuv0",
    "libzstd.so.1": "libzstd1",
    "libthai.so.0": "libthai0",
    "libdatrie.so.1": "libdatrie1",
    "libxkbcommon.so.0": "libxkbcommon0",
    # gdb
    "libbz2.so.1.0": "libbz2-1.0",
    "libcurl-gnutls.so.4": "libcurl3t64-gnutls",
    "libpython3.13.so.1.0": "libpython3.13",
    "libbabeltrace-ctf.so.1": "libbabeltrace1",
    "libbrotlidec.so.1": "libbrotli1",
    "libbrotlicommon.so.1": "libbrotli1",
    "liblber.so.2": "libldap2",
}


def run(cmd, env=None):
    return subprocess.run(cmd, capture_output=True, text=True, env=env).stdout


def load_index():
    os.makedirs(CACHE, exist_ok=True)
    path = os.path.join(CACHE, "Packages.xz")
    if not os.path.exists(path):
        import hashlib
        print("downloading index…", flush=True)
        inrel = urllib.request.urlopen(MIRROR + "dists/trixie/InRelease", timeout=60).read().decode()
        want = None
        sha_section = inrel.split("SHA256:", 1)[1] if "SHA256:" in inrel else ""
        for line in sha_section.splitlines()[1:]:
            parts = line.split()
            if len(parts) != 3:
                break
            if parts[2] == "main/binary-arm64/Packages.xz":
                want = parts[0]
        urllib.request.urlretrieve(INDEX, path + ".part")
        got = hashlib.sha256(open(path + ".part", "rb").read()).hexdigest()
        if not want or got != want:
            os.remove(path + ".part")
            raise SystemExit("Packages.xz SHA-256 does not match InRelease (%s vs %s)" % (got, want))
        os.replace(path + ".part", path)
    pkgs, cur = {}, {}
    for line in lzma.open(path, "rt", encoding="utf-8", errors="replace"):
        line = line.rstrip("\n")
        if not line:
            if "Package" in cur:
                pkgs[cur["Package"]] = cur
            cur = {}
        elif not line.startswith(" ") and ":" in line:
            k, v = line.split(":", 1)
            cur[k] = v.strip()
    return pkgs


def guess(soname, pkgs):
    if soname in OVERRIDE:
        return OVERRIDE[soname]
    m = re.match(r"lib(.+)\.so\.(\d+)", soname)
    if not m:
        return None
    base, ver = m.group(1).lower().replace("_", "-"), m.group(2)
    sep = "-" if base[-1].isdigit() else ""
    for cand in ("lib%s%s%s" % (base, sep, ver), "lib%s%s%st64" % (base, sep, ver)):
        if cand in pkgs:
            return cand
    return None


def download(pkgs, p):
    """Download package p into the cache; verify SHA-256 against the Debian index."""
    import hashlib
    info = pkgs[p]
    local = os.path.join(CACHE, os.path.basename(info["Filename"]))
    if not os.path.exists(local):
        tmp = local + ".part"
        urllib.request.urlretrieve(MIRROR + info["Filename"], tmp)
        os.replace(tmp, local)
    h = hashlib.sha256(open(local, "rb").read()).hexdigest()
    if h != info.get("SHA256"):
        os.remove(local)
        raise SystemExit("SHA-256 mismatch for %s (got %s, index %s) - removed" % (p, h, info.get("SHA256")))
    return local


def ar_members(data):
    assert data[:8] == b"!<arch>\n"
    i = 8
    while i < len(data):
        h = data[i:i + 60]
        name, size = h[:16].decode().strip().rstrip("/"), int(h[48:58])
        yield name, data[i + 60:i + 60 + size]
        i += 60 + size + (size & 1)


def unpack(deb, libdir):
    """Shared libs -> libdir; gdk-pixbuf loaders, gtk modules and schemas kept in their tree."""
    n = 0
    for name, blob in ar_members(open(deb, "rb").read()):
        if not name.startswith("data.tar"):
            continue
        with tarfile.open(fileobj=io.BytesIO(blob)) as t:
            for m in t.getmembers():
                p = m.name.lstrip("./")
                if not (m.isfile() or m.issym()):
                    continue
                if re.match(r"usr/lib/aarch64-linux-gnu/[^/]+\.so[.\d]*$", p):
                    dest = os.path.join(libdir, os.path.basename(p))
                elif p.startswith(("usr/lib/aarch64-linux-gnu/gdk-pixbuf-2.0/",
                                   "usr/lib/aarch64-linux-gnu/gtk-3.0/",
                                   "usr/share/glib-2.0/schemas/")):
                    dest = os.path.join(libdir, "..", p)
                else:
                    continue
                os.makedirs(os.path.dirname(dest), exist_ok=True)
                if os.path.lexists(dest):
                    os.remove(dest)
                if m.issym():
                    os.symlink(m.linkname, dest)
                else:
                    with open(dest, "wb") as f:
                        f.write(t.extractfile(m).read())
                    os.chmod(dest, 0o755)
                n += 1
    return n


def missing(targets, libdir):
    env = dict(os.environ, LD_LIBRARY_PATH=libdir + ":" + os.path.dirname(os.path.abspath(targets[0])))
    out = set()
    files = list(targets) + [os.path.join(libdir, f) for f in os.listdir(libdir) if ".so" in f]
    for f in files:
        for line in run(["ldd", f], env).splitlines():
            m = re.match(r"\s*(\S+) => not found", line)
            if m:
                out.add(m.group(1))
    return out


def unpack_headers(deb, root):
    """Development headers (usr/include, glib-2.0/include) -> root/include, root/lib/..."""
    n = 0
    for name, blob in ar_members(open(deb, "rb").read()):
        if not name.startswith("data.tar"):
            continue
        with tarfile.open(fileobj=io.BytesIO(blob)) as t:
            ms = [m for m in t.getmembers()
                  if (m.name.startswith("./usr/include/") or "/glib-2.0/include/" in m.name)
                  and not (m.issym() and m.linkname.startswith("/"))]
            for m in ms:
                m.name = m.name.replace("./usr/", "", 1)
            t.extractall(root, members=ms, filter="data")
            n += len(ms)
    return n


def unpack_file(deb, member, dest):
    """One file from a .deb (e.g. ./usr/bin/gdb) -> dest."""
    for name, blob in ar_members(open(deb, "rb").read()):
        if name.startswith("data.tar"):
            with tarfile.open(fileobj=io.BytesIO(blob)) as t:
                with open(dest, "wb") as f:
                    f.write(t.extractfile(t.getmember(member)).read())
                os.chmod(dest, 0o755)


def main():
    """
    fetchlibs.py <libdir> <binary-or-lib>...         resolve missing libs (ldd loop)
    fetchlibs.py --force <libdir> <pkg>...            take these packages' libs anyway
    fetchlibs.py --headers <root> <pkg>...            unpack development headers
    """
    if len(sys.argv) > 2 and sys.argv[1] in ("--force", "--headers"):
        mode, root, names = sys.argv[1], os.path.abspath(os.path.expanduser(sys.argv[2])), sys.argv[3:]
        os.makedirs(root, exist_ok=True)
        pkgs = load_index()
        for p in names:
            if p not in pkgs:
                raise SystemExit("no such package in trixie/main arm64: " + p)
            deb = download(pkgs, p)
            n = unpack(deb, root) if mode == "--force" else unpack_headers(deb, root)
            print("%-28s %-34s %4d files" % (p, pkgs[p]["Version"], n), flush=True)
        return
    libdir = os.path.abspath(os.path.expanduser(sys.argv[1]))
    targets = sys.argv[2:]
    os.makedirs(libdir, exist_ok=True)
    pkgs = load_index()
    own = {f for f in os.listdir(os.path.dirname(os.path.abspath(targets[0])))}  # app's own libs
    done, unknown = set(), set()
    for _ in range(15):
        need = {s for s in missing(targets, libdir) if s not in own} - unknown
        todo = {}
        for s in sorted(need):
            p = guess(s, pkgs)
            if not p:
                unknown.add(s)
            elif p not in done:
                todo.setdefault(p, []).append(s)
        if not todo:
            break
        for p, sonames in todo.items():
            local = download(pkgs, p)
            print("%-28s %-34s %4d files  (%s)" % (p, pkgs[p]["Version"], unpack(local, libdir),
                                                  " ".join(sonames)), flush=True)
            done.add(p)
    left = {s for s in missing(targets, libdir) if s not in own}
    print("\nstill missing:", " ".join(sorted(left)) or "nothing")
    if unknown:
        print("no package guess for:", " ".join(sorted(unknown)))


if __name__ == "__main__":
    main()
