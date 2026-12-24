<#
.SYNOPSIS
    Prints the right-click menu that Explorer makes of a key in the registry, submenus set in.

.DESCRIPTION
    For test.ps1. The key takes the place of HKEY_CLASSES_ROOT, but only within this process, so nobody else gets to see it.
#>
param([string]$Key, [string[]]$Files)
$ErrorActionPreference = 'Stop'
Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.Runtime.InteropServices;
using System.Text;

[ComImport, Guid("000214E6-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IShellFolder {
    void ParseDisplayName(); void EnumObjects(); void BindToObject(); void BindToStorage(); void CompareIDs(); void CreateViewObject(); void GetAttributesOf();
    void GetUIObjectOf(IntPtr window, uint count, [MarshalAs(UnmanagedType.LPArray)] IntPtr[] items, ref Guid id, IntPtr reserved,
        [MarshalAs(UnmanagedType.IUnknown)] out object made);
}
[ComImport, Guid("000214F4-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
public interface IContextMenu2 {
    void QueryContextMenu(IntPtr menu, uint index, uint first, uint last, uint flags);
    void InvokeCommand(); void GetCommandString();
    void HandleMenuMsg(uint message, IntPtr w, IntPtr l);
}
public static class Explorer {
    [DllImport("advapi32")] static extern int RegOverridePredefKey(IntPtr key, IntPtr by);
    [DllImport("shell32", CharSet = CharSet.Unicode, PreserveSig = false)] static extern void SHParseDisplayName(string name, IntPtr context, out IntPtr item, uint ask, out uint told);
    [DllImport("shell32", PreserveSig = false)] static extern void SHBindToParent(IntPtr item, ref Guid id, out IShellFolder folder, out IntPtr last);
    [DllImport("user32")] static extern IntPtr CreatePopupMenu();
    [DllImport("user32")] static extern int GetMenuItemCount(IntPtr menu);
    [DllImport("user32")] static extern IntPtr GetSubMenu(IntPtr menu, int index);
    [DllImport("user32", CharSet = CharSet.Unicode)] static extern int GetMenuStringW(IntPtr menu, uint index, StringBuilder text, int size, uint flags);

    static void List(IContextMenu2 from, IntPtr menu, string margin, List<string> lines) {
        for (int i = 0; i < GetMenuItemCount(menu); i++) {
            var text = new StringBuilder(300);
            GetMenuStringW(menu, (uint)i, text, text.Capacity, 0x400);
            if (text.Length > 0) lines.Add(margin + text.ToString().Replace("&", ""));
            IntPtr below = GetSubMenu(menu, i);
            if (below == IntPtr.Zero) continue;
            from.HandleMenuMsg(0x117, below, (IntPtr)i); // WM_INITMENUPOPUP: only now it gets its entries
            List(from, below, margin + "    ", lines);
        }
    }
    public static List<string> Menu(IntPtr classes, string[] files) {
        Guid folderId = typeof(IShellFolder).GUID, menuId = new Guid("000214E4-0000-0000-C000-000000000046");
        IShellFolder folder = null;
        var items = new List<IntPtr>();
        foreach (string file in files) {
            IntPtr item, last; uint told;
            SHParseDisplayName(file, IntPtr.Zero, out item, 0, out told);
            SHBindToParent(item, ref folderId, out folder, out last);
            items.Add(last);
        }
        int error = RegOverridePredefKey((IntPtr)unchecked((int)0x80000000), classes);
        if (error != 0) throw new System.ComponentModel.Win32Exception(error);
        object made;
        folder.GetUIObjectOf(IntPtr.Zero, (uint)items.Count, items.ToArray(), ref menuId, IntPtr.Zero, out made);
        IntPtr menu = CreatePopupMenu();
        ((IContextMenu2)made).QueryContextMenu(menu, 0, 1, 0x7fff, 0);
        var lines = new List<string>();
        List((IContextMenu2)made, menu, "", lines);
        return lines;
    }
}
'@
$classes = (Get-Item -LiteralPath $Key).Handle
[Explorer]::Menu($classes.DangerousGetHandle(), $Files)
