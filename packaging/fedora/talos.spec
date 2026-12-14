# SPDX-License-Identifier: GPL-2.0-only
#
# Builds against Fedora's Qt 6 by default. To build with a Qt from the Qt
# installer or aqt instead (the result still runs on Fedora's Qt), pass
#   --define "qt_prefix /path/to/Qt/6.x/gcc_64"
# together with --nodeps.

%global debug_package %{nil}

Name:           talos
Version:        1.0.11
Release:        1%{?dist}
Summary:        Desktop client for the Talon agent

License:        GPL-2.0-only AND (BSD-2-Clause OR CC0-1.0)
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  cmake >= 3.21
BuildRequires:  ninja-build
BuildRequires:  gcc-c++
BuildRequires:  desktop-file-utils
BuildRequires:  qt6-qtbase-devel >= 6.8
BuildRequires:  qt6-qtdeclarative-devel
BuildRequires:  qt6-qtmultimedia-devel
BuildRequires:  qt6-qtspeech-devel
BuildRequires:  qt6-qtpositioning-devel
BuildRequires:  qt6-linguist

# QML modules are loaded at run time, so nothing links against them.
Requires:       qt6-qtdeclarative%{?_isa} >= 6.8
Requires:       hicolor-icon-theme
# A speech engine for reading replies aloud, and fingerprint unlock.
Recommends:     qt6-qtspeech-speechd
Suggests:       fprintd

%description
Talos is a client for Talon, the multi-platform agentic AI harness. It talks
to a Talon daemon running the native bridge, on this computer or over the
network, including through a reverse proxy that requires a client
certificate.

It offers streaming chats with the model's reasoning and tool calls, file
attachments, per-chat model and effort, control of the daemon's settings,
plugins and skills, and lets this computer join Talon's device mesh.

%prep
%autosetup

%build
%cmake -G Ninja \
    -DCMAKE_BUILD_TYPE=Release \
    -DTALOS_BUILD_TESTS=OFF \
    -DCMAKE_SKIP_INSTALL_RPATH=ON \
    %{?qt_prefix:-DCMAKE_PREFIX_PATH=%{qt_prefix}}
%cmake_build

%install
%cmake_install

%check
desktop-file-validate %{buildroot}%{_datadir}/applications/dev.talos.client.desktop

%files
%license LICENSE third_party/monocypher/LICENCE.md
%doc README.md THIRD_PARTY.md
%{_bindir}/talos
%{_datadir}/applications/dev.talos.client.desktop
%{_datadir}/icons/hicolor/scalable/apps/dev.talos.client.svg

%changelog
* Mon Dec 14 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.11-1
- /auth signs Talon's backends in again; /whatsapp pairs WhatsApp; Settings > Agent can update Talon

* Wed Dec 09 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.10-1
- Settings > Agent can pick the heartbeat's model

* Wed Dec 09 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.9-1
- Every slash command shows and the list scrolls; /model --role heartbeat
  picks the heartbeat's model; desktops report uptime, load, memory and
  disk in the mesh status; macOS updates mount with diskutil image

* Mon Dec 07 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.8-1
- Messages keep their line breaks and show _underscores_ as italics, so
  reports like /usage read line by line; updates always come from
  thefalconry/talos; Windows builds know their own version again

* Wed Nov 25 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.7-1
- Updates download and install themselves, then restart Talos; on Android
  the installer opens in the app; the mesh can run commands through Shizuku

* Sat Nov 14 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.6-1
- Android: in-app updates, targets Android 17, wallpaper colours, bars in the
  page's colour; a release can be skipped on every platform

* Wed Nov 11 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.5-1
- Android: popups keep clear of the system bars and the keyboard; attachments
  open and save to Downloads; a reply's notification opens its chat

* Wed Nov 04 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.4-1
- Android: keep the keyboard inset across field switches and scroll into view

* Tue Nov 03 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.3-1
- Linux: touchpad scrolling follows the fingers from the start and glides
  on after a quick swipe, under both Wayland and X11 (issue #9)

* Mon Nov 02 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.2-1
- Android: the field being typed into stays above the keyboard, and the
  page no longer jumps when the keyboard changes between text and password
- Dialogs, menus, voice mode, the image viewer and the lock screen keep
  clear of the status bar, the navigation buttons and the keyboard

* Mon Nov 02 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.1-1
- Android release built with Qt 6.11, so it keeps clear of the system bars
  and the keyboard

* Mon Nov 02 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 1.0.0-1
- Android: room for the system bars and keyboard, sensible keyboard focus
  and keys, a precise reason when a client certificate won't open

* Mon Oct 12 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 0.3.0-1
- Credentials sealed by the app lock, limits on device control, pin and
  archive, formulas and flowcharts, quick-ask window, Spanish and Hindi

* Mon Oct 12 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 0.2.0-1
- Fallback addresses, search within a chat, and a round of hardening:
  replies can no longer make the app load remote content

* Mon Oct 12 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 0.1.3-1
- Slash commands on daemons that have no command list; pairing by page address

* Mon Oct 12 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 0.1.2-1
- Settings no longer passes clicks through to the chat list underneath

* Mon Oct 12 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 0.1.1-1
- Open client certificate bundles encrypted with RC2 or 3DES

* Sun Oct 11 2026 RisenID <94130108+RisenID@users.noreply.github.com> - 0.1.0-1
- First package
