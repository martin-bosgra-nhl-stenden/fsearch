Name:           fsearch
Version:        0.3
Release:        2.local%{?dist}
Summary:        Fast graphical file search utility

License:        GPL-2.0-or-later AND CC-BY-SA-4.0
URL:            https://github.com/cboxdoerfer/fsearch
# Source archive of the local Git revision, generated with git archive.
Source0:        %{name}-%{version}.tar.gz

BuildRequires:  gcc
BuildRequires:  meson
BuildRequires:  gettext
BuildRequires:  itstool
BuildRequires:  desktop-file-utils
BuildRequires:  appstream
BuildRequires:  pkgconfig(glib-2.0)
BuildRequires:  pkgconfig(gio-unix-2.0) >= 2.72
BuildRequires:  pkgconfig(pango)
BuildRequires:  pkgconfig(libpcre2-8) >= 10.21
BuildRequires:  pkgconfig(icu-uc)
BuildRequires:  pkgconfig(gtk4) >= 4.24
BuildRequires:  pkgconfig(libadwaita-1) >= 1.10

Requires:       hicolor-icon-theme

%global appid io.github.cboxdoerfer.FSearch

%description
FSearch is a file search application that uses an index to provide fast
search results, with filters, regular expressions and sortable columns.

%prep
%autosetup

%build
%meson
%meson_build

%install
%meson_install
%find_lang %{name} --with-gnome

%check
%meson_test
desktop-file-validate %{buildroot}%{_datadir}/applications/%{appid}.desktop
appstreamcli validate --no-net %{buildroot}%{_datadir}/metainfo/%{appid}.metainfo.xml

%files -f %{name}.lang
%license LICENSE
%doc README.md
%{_bindir}/fsearch
%{_datadir}/applications/%{appid}.desktop
%{_datadir}/metainfo/%{appid}.metainfo.xml
%{_datadir}/icons/hicolor/scalable/apps/%{appid}.svg
%{_mandir}/man1/fsearch.1*
