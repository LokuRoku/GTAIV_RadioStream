using System;
using System.Runtime.InteropServices;
using GTA;
using GTA.Native;

// Runs on ScriptHookDotNet's game tick. Never loads an ASI from the search path.
public sealed class RadioStreamControls : Script
{
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)]
    private static extern IntPtr GetModuleHandle(string name);

    [DllImport("kernel32.dll", ExactSpelling = true, CharSet = CharSet.Ansi)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);

    [UnmanagedFunctionPointer(CallingConvention.StdCall)]
    private delegate int MenuState(int decision);
    private MenuState menu;
    private bool pauseBlocked;
    private Ped weaponOwner;
    private bool weaponControlAvailable = true;
    private bool phoneControlAvailable = true;
    private bool nativeWheelAvailable = true;
    private readonly Pointer wheel = new Pointer(typeof(int));

    private void SetWeaponBlock(Player player)
    {
        if (!weaponControlAvailable) return;
        try
        {
            Ped ped = player == null ? null : player.Character;
            if (ReferenceEquals(ped, weaponOwner)) return;
            if (weaponOwner != null && weaponOwner.Exists())
                Function.Call("BLOCK_PED_WEAPON_SWITCHING", weaponOwner, false);
            weaponOwner = null;
            if (ped == null || !ped.Exists()) return;
            Function.Call("BLOCK_PED_WEAPON_SWITCHING", ped, true);
            weaponOwner = ped;
        }
        catch (Exception)
        {
            // A missing native must not abort the menu or leave pause blocked.
            if (weaponOwner == null) weaponControlAvailable = false;
        }
    }

    private void UpdatePhone()
    {
        if (!phoneControlAvailable) return;
        try
        {
            if (Function.Call<bool>("IS_MOBILE_PHONE_CALL_ONGOING"))
            {
                menu(6);
                return;
            }
            // Confirm through GTA's own query. The ASI advertises arrows
            // only while the phone restriction is confirmed.
            bool confirmed = menu(4) == 4 && Function.Call<bool>("CODE_WANTS_MOBILE_PHONE_REMOVED");
            menu(confirmed ? 5 : 6);
        }
        catch (Exception)
        {
            phoneControlAvailable = false;
            menu(6);
        }
    }

    private void PollWheel()
    {
        if (!nativeWheelAvailable) return;
        int delta;
        try
        {
            Function.Call("GET_MOUSE_WHEEL", wheel);
            delta = wheel;
        }
        catch (Exception)
        {
            // Some ScriptHook builds throw System.Exception for unsupported
            // calls. The ASI still handles WM_MOUSEWHEEL and keyboard input.
            nativeWheelAvailable = false;
            return;
        }
        if (delta != 0) menu(delta < 0 ? 2 : 3);
    }

    public RadioStreamControls()
    {
        Interval = 0;
        Tick += OnTick;
    }

    private void Restore()
    {
        SetWeaponBlock(null);
        if (!pauseBlocked) return;
        Function.Call("DISABLE_PAUSE_MENU", false);
        pauseBlocked = false;
    }

    private void OnTick(object sender, EventArgs args)
    {
        if (menu == null)
        {
            IntPtr module = GetModuleHandle("RadioStream.asi");
            if (module == IntPtr.Zero) return;
            IntPtr entry = GetProcAddress(module, "RadioStreamMenuV1");
            if (entry == IntPtr.Zero) return;
            menu = (MenuState)Marshal.GetDelegateForFunctionPointer(entry, typeof(MenuState));
        }
        try
        {
            int state = menu(0);
            if (state == 0) { Restore(); return; }
            if (Game.isMultiplayer || Game.Paused)
            {
                menu(-1);
                Restore();
                return;
            }
            Player player = Game.LocalPlayer;
            // Respect cutscenes and other scripts without changing player control.
            if (player == null || !player.CanControlCharacter)
            {
                menu(-1);
                Restore();
                return;
            }
            if (state == 1)
            {
                Restore();
                menu(1);
                return;
            }
            if (!pauseBlocked)
            {
                pauseBlocked = true;
                Function.Call("DISABLE_PAUSE_MENU", true);
            }
            SetWeaponBlock(player);
            UpdatePhone();
            PollWheel();
        }
        catch
        {
            menu(-1);
            Restore();
            throw;
        }
    }

    protected override void Dispose(bool disposing)
    {
        try
        {
            if (disposing)
            {
                if (menu != null) menu(-1);
                Restore();
            }
        }
        finally { base.Dispose(disposing); }
    }
}
