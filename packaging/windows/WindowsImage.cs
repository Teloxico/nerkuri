// Compare the image signed by Windows, excluding the attached certificate.
// Loaded by Check-Programs.ps1 only after validating the Authenticode publisher.
using System;
using System.ComponentModel;
using System.IO;
using System.Runtime.InteropServices;
using Microsoft.Win32.SafeHandles;

namespace Nerkuri
{
    public static class WindowsImage
    {
        [DllImport("wintrust.dll", ExactSpelling = true, CharSet = CharSet.Unicode, SetLastError = true)]
        private static extern bool CryptCATAdminAcquireContext2(out IntPtr context,
            IntPtr subsystem, string algorithm, IntPtr policy, uint flags);

        [DllImport("wintrust.dll", ExactSpelling = true, SetLastError = true)]
        private static extern bool CryptCATAdminCalcHashFromFileHandle2(IntPtr context,
            SafeFileHandle file, ref uint length, [Out] byte[] hash, uint flags);

        [DllImport("wintrust.dll", ExactSpelling = true)]
        private static extern bool CryptCATAdminReleaseContext(IntPtr context, uint flags);

        public static string Digest(string path)
        {
            using var file = File.OpenRead(path);
            if (!CryptCATAdminAcquireContext2(out var context, IntPtr.Zero, "SHA256", IntPtr.Zero, 0))
                throw new Win32Exception();
            try
            {
                uint length = 32;
                var hash = new byte[length];
                if (!CryptCATAdminCalcHashFromFileHandle2(context, file.SafeFileHandle, ref length, hash, 0))
                    throw new Win32Exception();
                if (length != hash.Length) throw new InvalidDataException("Unexpected Windows digest length.");
                return Convert.ToHexString(hash);
            }
            finally { CryptCATAdminReleaseContext(context, 0); }
        }
    }
}
