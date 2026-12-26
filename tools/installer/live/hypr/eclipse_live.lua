-- The live image's session settings (tools/installer/mkinstaller.sh), as on
-- an installed Eclipse FreeBSD desktop.

hl.on("hyprland.start", function()
    hl.exec_cmd("gsettings set org.gnome.desktop.interface color-scheme prefer-dark")
    hl.exec_cmd("gsettings set org.gnome.desktop.interface gtk-theme Adwaita-dark")
    -- no systemd user manager: hand the session env to dbus so activated
    -- services (the portals) can find the compositor.
    hl.exec_cmd("dbus-update-activation-environment WAYLAND_DISPLAY XDG_CURRENT_DESKTOP XDG_SESSION_TYPE HYPRLAND_INSTANCE_SIGNATURE")
    -- the live system is the installer: it opens with the desktop (close it
    -- for the recovery tools; the launcher opens it again)
    hl.exec_cmd("/usr/local/bin/eclipse-installer")
end)

-- GTK's default (Vulkan) renderer hits a Honeykrisp VM-bind timeout that
-- hangs the GPU, and hangs on Hyprland looking for
-- org.gnome.Mutter.ServiceChannel; its GL renderer works.
hl.env("GSK_RENDERER", "gl")

-- the touchpad as a Mac's: two fingers click for the right button (Super +
-- that drag resizes a window) and scroll naturally; windows also resize
-- from their edges
hl.config({ input = { touchpad = { clickfinger_behavior = true, natural_scroll = true } } })
hl.config({ general = { resize_on_border = true } })

-- the browser
hl.bind("SUPER + B", hl.dsp.exec_cmd("chrome"))

-- the installer floats in the middle, as an installer does, not tiled
hl.window_rule({
    name   = "float-installer",
    match  = { class = "io.github.bjthompson805.EclipseInstaller" },
    float  = true,
    size   = { 900, 720 },
    center = true,
})
