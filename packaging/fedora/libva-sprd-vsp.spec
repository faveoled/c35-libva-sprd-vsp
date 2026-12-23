Name:           libva-sprd-vsp
Version:        0.1.0
Release:        1%{?dist}
Summary:        VA-API hardware video decode driver for UNISOC UMS9230 (VSP IP20)
License:        MIT
ExclusiveArch:  aarch64

BuildRequires:  gcc
BuildRequires:  meson
BuildRequires:  ninja-build
BuildRequires:  pkgconfig(libva) >= 1.14.0
BuildRequires:  kernel-headers
Requires:       libva%{?_isa}

%description
Standalone VA-API (libva) video decode driver (sprd_vsp_drv_video.so) for
UNISOC UMS9230 / T606 VSP IP20 hardware on mainline Linux (/dev/sprd_vsp),
exporting linear NV12 DMA-BUF surfaces via VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2
for zero-copy Panfrost / Wayland playback.

%build
%meson -Dinstall_symlinks=true -Dbuild_tests=true
%meson_build

%check
%meson_test

%install
%meson_install

%files
%{_libdir}/dri/sprd_vsp_drv_video.so
%{_libdir}/dri/sprd_drv_video.so
%{_libdir}/dri/panfrost_drv_video.so
