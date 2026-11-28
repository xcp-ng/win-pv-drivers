<#
.SYNOPSIS
Creates a FAT12/FAT16 volume image from a directory.

.DESCRIPTION
Packs the contents of a directory into a FAT12 or FAT16 volume image (no
partition table), following the Microsoft FAT specification (fatgen103).

The main use is the UEFI El Torito boot image of an ISO (New-IsoImage.ps1
-EfiBootImage): the firmware boots \EFI\BOOT\BOOT<arch>.EFI (BOOTX64.EFI,
BOOTIA32.EFI, BOOTAA64.EFI...) from it.

FAT12 is used when it fits (about 2 MB of data), FAT16 otherwise (up to about
2 GB). Names that fit 8.3 are stored as uppercase short names, plus a long name
entry if their case differs; other names get a long name entry and a generated
~N alias. Files are laid out contiguously, in name order, with their last
write times, so identical input produces an identical image.

Directory symbolic links and junctions are not supported.

.PARAMETER Path
Directory whose contents become the root of the FAT volume.

.PARAMETER ImageFilePath
Output image file. Overwritten if it exists.

.PARAMETER VolumeLabel
FAT volume label (up to 11 characters).

.PARAMETER VolumeId
FAT volume serial number. Default: derived from the image contents.

.EXAMPLE
.\New-FatImage.ps1 -Path .\files -ImageFilePath files.img -VolumeLabel DATA

.EXAMPLE
# UEFI boot image, with .\efiboot\EFI\BOOT\BOOTX64.EFI
.\New-FatImage.ps1 .\efiboot efiboot.img
.\New-IsoImage.ps1 .\media boot.iso -FileSystem ISO9660,Joliet,UDF -EfiBootImage efiboot.img
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory, Position = 0)]
    [string]$Path,
    [Parameter(Mandatory, Position = 1)]
    [string]$ImageFilePath,
    [Parameter()]
    # Short name characters; the first one cannot be a space.
    [ValidatePattern('^[A-Za-z0-9$%''\-_@~`!(){}^#&][A-Za-z0-9 $%''\-_@~`!(){}^#&]{0,10}$')]
    [string]$VolumeLabel,
    [Parameter()]
    [Nullable[uint32]]$VolumeId
)

$ErrorActionPreference = "Stop"

if (-not (Test-Path -LiteralPath $Path -PathType Container)) {
    throw "Path: directory not found: $Path"
}
$Path = (Resolve-Path -LiteralPath $Path).ProviderPath
$ImageFilePath = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($ImageFilePath)

# C# 5 only: Windows PowerShell compiles this with the .NET Framework compiler.
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.IO;
using System.Text;

namespace XenTools {
    public static class FatImage {
        const int SectorSize = 512;
        const int DirEntrySize = 32;
        // FAT12 < 4085 <= FAT16 < 65525 clusters. Stay 16 clusters away from the
        // cut-over points, since a lot of FAT code gets them slightly wrong.
        const int Fat12MaxClusters = 4085 - 1 - 16;
        const int Fat16MinClusters = 4085 + 16;
        const int Fat16MaxClusters = 65525 - 1 - 16;
        const int MaxDirEntries = 65536;
        const byte AttrDirectory = 0x10;
        const byte AttrArchive = 0x20;
        const byte AttrVolumeId = 0x08;
        const byte AttrLongName = 0x0F;
        const string SfnSpecialChars = "$%'-_@~`!(){}^#&";

        class Node {
            public string Name;
            public string FullPath;
            public bool IsDirectory;
            public long Size;
            public DateTime Time;
            public List<Node> Children = new List<Node>();
            public byte[] ShortName;
            public bool NeedsLongName;
            public uint FirstCluster;
            public uint ClusterCount;

            public int EntryCount {
                get { return 1 + (NeedsLongName ? (Name.Length + 12) / 13 : 0); }
            }
        }

        public static string Build(string sourceDir, string imagePath, string label, uint? volumeId) {
            var root = Scan(new DirectoryInfo(sourceDir));

            int rootEntries = 0;
            foreach (var child in root.Children) {
                rootEntries += child.EntryCount;
            }
            if (!string.IsNullOrEmpty(label)) {
                rootEntries++;
            }
            rootEntries = Math.Max(512, (rootEntries + 15) / 16 * 16);
            if (rootEntries > 0xFFF0) {
                throw new InvalidOperationException("Too many entries in the root directory");
            }
            int rootSectors = rootEntries * DirEntrySize / SectorSize;

            // Pick the smallest cluster size giving a valid FAT12 or FAT16 cluster count.
            int sectorsPerCluster = 0;
            uint clusterCount = 0;
            bool fat12 = false;
            for (int spc = 1; spc <= 64; spc *= 2) {
                long needed = CountClusters(root, spc * SectorSize, true);
                if (needed <= Fat12MaxClusters) {
                    sectorsPerCluster = spc;
                    clusterCount = (uint)Math.Max(1, needed);
                    fat12 = true;
                    break;
                }
                if (needed <= Fat16MaxClusters) {
                    sectorsPerCluster = spc;
                    clusterCount = (uint)Math.Max(Fat16MinClusters, needed);
                    break;
                }
            }
            if (sectorsPerCluster == 0) {
                throw new InvalidOperationException("Content too large for FAT16");
            }
            int clusterSize = sectorsPerCluster * SectorSize;

            long fatBytes = fat12 ? ((clusterCount + 2) * 3 + 1) / 2 : (clusterCount + 2) * 2;
            int fatSectors = (int)((fatBytes + SectorSize - 1) / SectorSize);
            const int reservedSectors = 1;
            const int numFats = 2;
            long dataStart = (long)(reservedSectors + numFats * fatSectors + rootSectors) * SectorSize;
            long totalSectors = reservedSectors + numFats * fatSectors + rootSectors + (long)clusterCount * sectorsPerCluster;
            if (totalSectors * SectorSize > int.MaxValue) {
                throw new InvalidOperationException("Image too large");
            }
            var image = new byte[totalSectors * SectorSize];

            // Allocate clusters contiguously, depth first.
            uint next = 2;
            Allocate(root, clusterSize, ref next);

            // Boot sector
            image[0] = 0xEB; image[1] = 0x3C; image[2] = 0x90;
            Encoding.ASCII.GetBytes("MSWIN4.1").CopyTo(image, 3);
            PutU16(image, 11, SectorSize);
            image[13] = (byte)sectorsPerCluster;
            PutU16(image, 14, reservedSectors);
            image[16] = numFats;
            PutU16(image, 17, rootEntries);
            if (totalSectors < 0x10000) {
                PutU16(image, 19, (int)totalSectors);
            } else {
                PutU32(image, 32, (uint)totalSectors);
            }
            image[21] = 0xF8;
            PutU16(image, 22, fatSectors);
            PutU16(image, 24, 63);
            PutU16(image, 26, 255);
            image[36] = 0x80;
            image[38] = 0x29;
            PutPadded(image, 43, string.IsNullOrEmpty(label) ? "NO NAME" : label.ToUpperInvariant(), 11);
            PutPadded(image, 54, fat12 ? "FAT12" : "FAT16", 8);
            // Boot code for BIOS: int 18h (boot failed, try next device), then halt.
            image[62] = 0xCD; image[63] = 0x18; image[64] = 0xF4; image[65] = 0xEB; image[66] = 0xFD;
            image[510] = 0x55; image[511] = 0xAA;

            // FAT
            int fatOffset = reservedSectors * SectorSize;
            SetFat(image, fatOffset, fat12, 0, fat12 ? 0xFF8u : 0xFFF8u);
            SetFat(image, fatOffset, fat12, 1, fat12 ? 0xFFFu : 0xFFFFu);
            WriteChains(image, fatOffset, fat12, root);
            Buffer.BlockCopy(image, fatOffset, image, fatOffset + fatSectors * SectorSize, fatSectors * SectorSize);

            // Root directory
            int rootOffset = (reservedSectors + numFats * fatSectors) * SectorSize;
            int pos = rootOffset;
            if (!string.IsNullOrEmpty(label)) {
                PutPadded(image, pos, label.ToUpperInvariant(), 11);
                image[pos + 11] = AttrVolumeId;
                PutTime(image, pos + 22, root.Time);
                pos += DirEntrySize;
            }
            foreach (var child in root.Children) {
                pos = WriteEntry(image, pos, child);
            }

            WriteData(image, dataStart, clusterSize, root, 0);

            uint id;
            if (volumeId.HasValue) {
                id = volumeId.Value;
            } else {
                // FNV-1a over the image, so identical input gives an identical image.
                id = 2166136261;
                foreach (byte b in image) {
                    id = (id ^ b) * 16777619;
                }
            }
            PutU32(image, 39, id);

            File.WriteAllBytes(imagePath, image);
            return string.Format("{0}, {1} clusters of {2} bytes, {3} bytes, volume ID {4:X4}-{5:X4}",
                fat12 ? "FAT12" : "FAT16", clusterCount, clusterSize, image.Length, id >> 16, id & 0xFFFF);
        }

        static Node Scan(DirectoryInfo dir) {
            var node = new Node { Name = dir.Name, FullPath = dir.FullName, IsDirectory = true, Time = dir.LastWriteTime };
            var items = new List<FileSystemInfo>(dir.GetFileSystemInfos());
            items.Sort(delegate (FileSystemInfo a, FileSystemInfo b) {
                return string.Compare(a.Name, b.Name, StringComparison.OrdinalIgnoreCase);
            });
            foreach (var item in items) {
                Node child;
                if ((item.Attributes & FileAttributes.Directory) != 0) {
                    if ((item.Attributes & FileAttributes.ReparsePoint) != 0) {
                        throw new InvalidOperationException("Directory links are not supported: " + item.FullName);
                    }
                    child = Scan((DirectoryInfo)item);
                } else {
                    var file = (FileInfo)item;
                    if (file.Length > uint.MaxValue) {
                        throw new InvalidOperationException("File too large for FAT: " + file.FullName);
                    }
                    child = new Node { Name = file.Name, FullPath = file.FullName, Size = file.Length, Time = file.LastWriteTime };
                }
                if (child.Name.Length > 255) {
                    throw new InvalidOperationException("Name too long for FAT: " + child.FullPath);
                }
                node.Children.Add(child);
            }
            AssignShortNames(node);
            return node;
        }

        static bool IsSfnChar(char c) {
            return (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || SfnSpecialChars.IndexOf(c) >= 0;
        }

        static string SfnKey(string b, string e) {
            return b.PadRight(8) + e.PadRight(3);
        }

        // Short names and long names form a single case-insensitive name space
        // within a directory (fatgen103, "Name Matching In Short & Long Names").
        static void AssignShortNames(Node dir) {
            var used = new HashSet<string>();
            var longNames = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
            foreach (var child in dir.Children) {
                longNames.Add(child.Name);
            }

            // First, names that fit 8.3 map directly to their uppercase form, so
            // that generated aliases cannot take them.
            var pending = new List<Node>();
            foreach (var child in dir.Children) {
                string key = Exact83(child.Name);
                if (key != null && used.Add(key)) {
                    child.ShortName = Encoding.ASCII.GetBytes(key);
                    // Keep the original case in a long name entry (DIR_NTRes must be 0).
                    child.NeedsLongName = child.Name != child.Name.ToUpperInvariant();
                } else {
                    pending.Add(child);
                }
            }

            // Then basis name + numeric tail for everything else.
            foreach (var child in pending) {
                child.NeedsLongName = true;
                child.ShortName = GenerateAlias(child, used, longNames);
            }
        }

        // Returns the 11-byte short name if the name fits 8.3 once uppercased, else null.
        static string Exact83(string name) {
            string upper = name.ToUpperInvariant();
            int dot = upper.IndexOf('.');
            if (dot != upper.LastIndexOf('.')) {
                return null;
            }
            string b = dot >= 0 ? upper.Substring(0, dot) : upper;
            string e = dot >= 0 ? upper.Substring(dot + 1) : "";
            if (b.Length < 1 || b.Length > 8 || e.Length > 3 || (dot >= 0 && e.Length == 0)) {
                return null;
            }
            foreach (char c in b + e) {
                if (!IsSfnChar(c)) {
                    return null;
                }
            }
            return SfnKey(b, e);
        }

        // fatgen103 basis-name and numeric-tail generation.
        static byte[] GenerateAlias(Node node, HashSet<string> used, HashSet<string> longNames) {
            string upper = node.Name.ToUpperInvariant().Replace(" ", "").TrimStart('.');
            int firstDot = upper.IndexOf('.');
            int lastDot = upper.LastIndexOf('.');
            string b = Sanitize(firstDot >= 0 ? upper.Substring(0, firstDot) : upper);
            string e = Sanitize(lastDot >= 0 ? upper.Substring(lastDot + 1) : "");
            if (e.Length > 3) {
                e = e.Substring(0, 3);
            }
            if (b.Length == 0) {
                b = "_";
            }
            for (int n = 1; n <= 999999; n++) {
                string tail = "~" + n;
                string candidate = b.Substring(0, Math.Min(b.Length, 8 - tail.Length)) + tail;
                string key = SfnKey(candidate, e);
                string dotted = e.Length > 0 ? candidate + "." + e : candidate;
                if (!used.Contains(key) && !longNames.Contains(dotted)) {
                    used.Add(key);
                    return Encoding.ASCII.GetBytes(key);
                }
            }
            throw new InvalidOperationException("Cannot generate short name for " + node.FullPath);
        }

        static string Sanitize(string s) {
            var sb = new StringBuilder();
            foreach (char c in s) {
                sb.Append(IsSfnChar(c) ? c : '_');
            }
            return sb.ToString();
        }

        static long DirClusters(Node dir, int clusterSize) {
            int entries = 2;
            foreach (var child in dir.Children) {
                entries += child.EntryCount;
            }
            if (entries > MaxDirEntries) {
                throw new InvalidOperationException("Too many entries in directory: " + dir.FullPath);
            }
            return Math.Max(1, ((long)entries * DirEntrySize + clusterSize - 1) / clusterSize);
        }

        static long CountClusters(Node node, int clusterSize, bool isRoot) {
            if (!node.IsDirectory) {
                return (node.Size + clusterSize - 1) / clusterSize;
            }
            long total = isRoot ? 0 : DirClusters(node, clusterSize);
            foreach (var child in node.Children) {
                total += CountClusters(child, clusterSize, false);
            }
            return total;
        }

        static void Allocate(Node node, int clusterSize, ref uint next) {
            foreach (var child in node.Children) {
                child.ClusterCount = child.IsDirectory
                    ? (uint)DirClusters(child, clusterSize)
                    : (uint)((child.Size + clusterSize - 1) / clusterSize);
                child.FirstCluster = child.ClusterCount > 0 ? next : 0;
                next += child.ClusterCount;
                if (child.IsDirectory) {
                    Allocate(child, clusterSize, ref next);
                }
            }
        }

        static void SetFat(byte[] image, int fatOffset, bool fat12, uint cluster, uint value) {
            if (fat12) {
                int off = fatOffset + (int)(cluster + cluster / 2);
                int v = (int)(value & 0xFFF);
                if ((cluster & 1) == 0) {
                    image[off] = (byte)v;
                    image[off + 1] = (byte)((image[off + 1] & 0xF0) | (v >> 8));
                } else {
                    image[off] = (byte)((image[off] & 0x0F) | ((v << 4) & 0xF0));
                    image[off + 1] = (byte)(v >> 4);
                }
            } else {
                PutU16(image, fatOffset + (int)cluster * 2, (int)value);
            }
        }

        static void WriteChains(byte[] image, int fatOffset, bool fat12, Node node) {
            foreach (var child in node.Children) {
                for (uint i = 0; i < child.ClusterCount; i++) {
                    uint cluster = child.FirstCluster + i;
                    uint value = i + 1 < child.ClusterCount ? cluster + 1 : (fat12 ? 0xFFFu : 0xFFFFu);
                    SetFat(image, fatOffset, fat12, cluster, value);
                }
                if (child.IsDirectory) {
                    WriteChains(image, fatOffset, fat12, child);
                }
            }
        }

        static byte LfnChecksum(byte[] shortName) {
            byte sum = 0;
            foreach (byte b in shortName) {
                sum = (byte)(((sum & 1) << 7) + (sum >> 1) + b);
            }
            return sum;
        }

        static int WriteEntry(byte[] image, int pos, Node node) {
            if (node.NeedsLongName) {
                int count = (node.Name.Length + 12) / 13;
                byte checksum = LfnChecksum(node.ShortName);
                int[] charOffsets = { 1, 3, 5, 7, 9, 14, 16, 18, 20, 22, 24, 28, 30 };
                for (int seq = count; seq >= 1; seq--) {
                    image[pos] = (byte)(seq | (seq == count ? 0x40 : 0));
                    image[pos + 11] = AttrLongName;
                    image[pos + 13] = checksum;
                    for (int k = 0; k < 13; k++) {
                        int idx = (seq - 1) * 13 + k;
                        int ch = idx < node.Name.Length ? node.Name[idx] : (idx == node.Name.Length ? 0 : 0xFFFF);
                        PutU16(image, pos + charOffsets[k], ch);
                    }
                    pos += DirEntrySize;
                }
            }
            WriteShortEntry(image, pos, node.ShortName, node.IsDirectory ? AttrDirectory : AttrArchive,
                node.FirstCluster, node.IsDirectory ? 0 : (uint)node.Size, node.Time);
            return pos + DirEntrySize;
        }

        static void WriteShortEntry(byte[] image, int pos, byte[] name, byte attr, uint cluster, uint size, DateTime time) {
            name.CopyTo(image, pos);
            image[pos + 11] = attr;
            PutTime(image, pos + 14, time);   // creation
            PutU16(image, pos + 18, FatDate(time));   // last access
            PutTime(image, pos + 22, time);   // last write
            PutU16(image, pos + 26, (int)cluster);
            PutU32(image, pos + 28, size);
        }

        static void WriteData(byte[] image, long dataStart, int clusterSize, Node dir, uint dirCluster) {
            foreach (var child in dir.Children) {
                long offset = dataStart + (long)(child.FirstCluster - 2) * clusterSize;
                if (child.IsDirectory) {
                    int pos = (int)offset;
                    WriteShortEntry(image, pos, Encoding.ASCII.GetBytes(".          "), AttrDirectory, child.FirstCluster, 0, child.Time);
                    WriteShortEntry(image, pos + DirEntrySize, Encoding.ASCII.GetBytes("..         "), AttrDirectory, dirCluster, 0, child.Time);
                    pos += 2 * DirEntrySize;
                    foreach (var grandchild in child.Children) {
                        pos = WriteEntry(image, pos, grandchild);
                    }
                    WriteData(image, dataStart, clusterSize, child, child.FirstCluster);
                } else if (child.Size > 0) {
                    using (var fs = File.OpenRead(child.FullPath)) {
                        int read = 0;
                        while (read < child.Size) {
                            int n = fs.Read(image, (int)offset + read, (int)child.Size - read);
                            if (n <= 0) {
                                throw new IOException("File changed while reading: " + child.FullPath);
                            }
                            read += n;
                        }
                    }
                }
            }
        }

        static DateTime ClampTime(DateTime t) {
            var min = new DateTime(1980, 1, 1);
            var max = new DateTime(2107, 12, 31, 23, 59, 58);
            return t < min ? min : (t > max ? max : t);
        }

        static int FatDate(DateTime t) {
            t = ClampTime(t);
            return ((t.Year - 1980) << 9) | (t.Month << 5) | t.Day;
        }

        static void PutTime(byte[] image, int pos, DateTime t) {
            t = ClampTime(t);
            PutU16(image, pos, (t.Hour << 11) | (t.Minute << 5) | (t.Second / 2));
            PutU16(image, pos + 2, FatDate(t));
        }

        static void PutU16(byte[] b, int pos, int v) {
            b[pos] = (byte)v;
            b[pos + 1] = (byte)(v >> 8);
        }

        static void PutU32(byte[] b, int pos, uint v) {
            b[pos] = (byte)v;
            b[pos + 1] = (byte)(v >> 8);
            b[pos + 2] = (byte)(v >> 16);
            b[pos + 3] = (byte)(v >> 24);
        }

        static void PutPadded(byte[] b, int pos, string s, int len) {
            Encoding.ASCII.GetBytes(s.PadRight(len).Substring(0, len)).CopyTo(b, pos);
        }
    }
}
'@

$summary = [XenTools.FatImage]::Build($Path, $ImageFilePath, $VolumeLabel, $VolumeId)
Write-Verbose "Created $ImageFilePath ($summary)"
