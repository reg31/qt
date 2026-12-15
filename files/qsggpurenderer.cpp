// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "qsggpurenderer_p.h"
#include "qsggpulayeratlas_p.h"

#include <QtQuick/qsgflatcolormaterial.h>
#include <QtQuick/qsgvertexcolormaterial.h>
#include <QtQuick/private/qsgbatchrenderer_p.h>
#include <QtQuick/private/qsgdefaultrendercontext_p.h>
#include <QtQuick/private/qsgdefaultinternalrectanglenode_p.h>
#include <QtQuick/private/qsgareaallocator_p.h>
#include <QtQuick/private/qsgmaterialshader_p.h>
#include <QtQuick/private/qsgnodeupdater_p.h>
#include <QtQuick/private/qsgadaptationlayer_p.h>
#include <QtQuick/private/qsgrendernode_p.h>
#include <QtQuick/private/qsgtexture_p.h>

#include <QtCore/qalgorithms.h>
#include <QtCore/qbitarray.h>
#include <QtCore/qbytearray.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qmath.h>
#include <QtCore/qmutex.h>
#include <QtCore/qscopeguard.h>
#if defined(Q_OS_ANDROID) || (defined(Q_OS_WIN) && QT_CONFIG(opengl))
#include <QtCore/qcryptographichash.h>
#endif

#include <QtGui/private/qrhi_p.h>
#include <QtGui/qimage.h>
#include <QtGui/qtransform.h>
#include <QtGui/qwindow.h>
#if (defined(Q_OS_ANDROID) || defined(Q_OS_WIN)) && QT_CONFIG(opengl)
#include <QtGui/qopenglcontext.h>
#endif

#if defined(Q_OS_ANDROID)
#include <QtCore/qapplicationstatic.h>
#include <QtCore/qcoreapplication.h>
#include <QtCore/qcoreevent.h>
#include <QtCore/qfileinfo.h>
#include <QtCore/qstandardpaths.h>
#include <QtCore/qsysinfo.h>
#include <QtCore/qthread.h>
#include <QtGui/qguiapplication.h>
#include <QtGui/qoffscreensurface.h>
#include <QtQml/qqmlengine.h>
#include <QtQuick/qquickwindow.h>
#include <QtQuick/private/qsgdistancefieldglyphnode_p_p.h>
#include <QtQuick/private/qsginternaltextnode_p.h>
#include <QtQuick/private/qsgrhisupport_p.h>
#include <rhi/qrhi_platform.h>
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
#include <QtGui/private/qrhivulkan_p.h>
#endif
#endif

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <concepts>
#include <limits>
#include <memory>
#include <new>
#include <numeric>
#include <optional>
#include <ranges>
#include <span>
#include <tuple>
#include <typeinfo>
#include <unordered_map>
#include <utility>

QT_BEGIN_NAMESPACE

namespace QSGGpuRenderer {

Q_LOGGING_CATEGORY(lcGpuRenderer, "qt.scenegraph.renderer.gpu")

static constexpr int rootPromotionThreshold = 16;

static constexpr quint32 shaderTextureCount = 8;
static const quint32 texSlotsPerSet = qEnvironmentVariableIsSet("QSG_GPU_STRICT_TEXTURING")
        ? 1 : shaderTextureCount;

static constexpr int texturesPerPage = 1024;
static constexpr int samplerCapacity = 18;
static constexpr int sceneStorageBufferCount = 6;
static constexpr int quadVertexStorageBlocks = 4;
static constexpr int quadFragmentStorageBlocks = 4;
static constexpr int quadCombinedStorageBlocks = quadVertexStorageBlocks + quadFragmentStorageBlocks;
using Binding = QRhiShaderResourceBinding;
using Qt::StringLiterals::operator""_L1;

namespace {
constexpr int gradientBufferBinding = 8;
constexpr int cullChunkBufferBinding = 9;
constexpr int tileEntryBufferBinding = 12;
constexpr int RecordsPerRow = 256;
constexpr int PrimTextureBinding = 10;
constexpr int StateTextureBinding = 11;
constexpr int RootTextureBinding = 12;
constexpr quint32 BaseOpaqueBit = 1u << 12;

constexpr bool isSimpleQuadMaterial(quint32 kindTex)
{
    using enum MaterialKind;
    const auto kind = MaterialKind(kindTex & 0xffu);
    return kind == FlatColor || kind == Texture || kind == AtlasTexture;
}

template <typename... T>
void deleteAndNull(T *&...objects)
{
    ((delete objects, objects = nullptr), ...);
}

template<typename... Containers>
void clearAll(Containers &...containers)
{
    (containers.clear(), ...);
}

template<typename... Containers>
void deleteAllAndClear(Containers &...containers)
{
    ((qDeleteAll(containers), containers.clear()), ...);
}

enum class GlesShader {
    Vertex, BasicVertex, Clip, NoClip, SingleClip, SingleNoClip, Compact, CompactAlpha, CompactVertex
};

#if !defined(Q_OS_ANDROID)
QShader loadGlesShader(GlesShader) { return {}; }
#else
constexpr char glesVertexPack[] =
    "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"
    "+peW+G/mtjh1zf9A/gd5OJ+0";

constexpr char glesBasicVertexPack[] =
    "AAAPn3icrVffb9s2EGazbhjcYiiKIdgjiwGFnHlC7CRFgaBFsRXF8tAhaJq8GopMJ2xlSaAkx/Gwv337jqQoWlKdda0AORR5"
    "3/34eEdeGGMDZp57eHeZYoLFLMPfGTthKX4FW2HlMYn8Yx/W83yH93u2ZFNW4ZexHbzfbAP8qIULWBOwI9gprBYEIl+2AXc1"
    "MGYJkyzvOLlzt80Fi1gJiIKCCGoM8P424A/WZgZxIgfidxFiIDksSLhYWsi32yC0BY/YBQCC3bBzdgku55ZXM8fYHy3Mjg4r"
    "h08Z+6A3r4RsBpOMPbAyrzz5R/XgMUAStAmEdIbRGiOj7pU2ueWhLdrVNiXIfOelDG1gYMMb9EF/gkhp+f8U8EEfcFdHmAH4"
    "KdjDbS7f9RD1e4x2rfmm5773jffes2bt4dufl0IVMkv5wXifi2IwKEpVxSU/VXIx+GvA8SxFfMiViMvj5rNavnMTlUxLHmdJ"
    "przvooxKcZLOxMqb/CjT2ft6Zp5kUcnXnlKxKlV0PPj72HnxZzYTZ6TJurKIykO+mmdq4evI8iiW5a3vTSLztnGVZaWd8yxc"
    "SHFzflnNfQO5yj4gOrDinJvwXK5EcibXwsCrVJIbDs+XGGA+iW6zqgwuEalMr/gLPt4f8lr4Wl5d57wqokWeCDV5DUtyASIz"
    "NSuOe6DjLVBN8BbsZAuWqHDQGptkcUQxAwyXZWpZ02KWt67kwZBjxjC0nFbLPpmxkzmATBGLVJxmRZ8kfJ4ntKEQ19aXU28n"
    "u/KHXXlsoFAySvrE9z1xnXBQb9K2K3vUlc0jmABfUkdriEEgkhCBNi/J0VFdAErOxNDmlRJlpVKuoQGWg0DL8qd8cnRUDfle"
    "LT/itGoWX77kz6vhEAk3GFA9cmT7jAaetdqAnskjFS3gvGylvp6fjomxykybGKLZTImiwHwrGg0Y1bihVaV5qAkGqBQoiTei"
    "jK8DL5FHTu0vNt7JCNTT26516KCPYD+s1yxPLsjfZFm8z95QmQd3mCMDQ0P+Z6Cck+PaSfzUMYYrb3zrjdddO27tBgp0dGbj"
    "9IlCG2csv42wz6ugW5K1Xxs700of0hVoxrZEqfp4gU+fi+th5ku0TL6KloNGi6HX3RCaYz36/9Vx9MXVoeeKzdrwT+puRIeb"
    "xWFMG9UT6LHiG9XhYg46ebVpy6rpqQrjZ7gaWqGC0tuO1u3ExW3xtU6cJrD/wqmNtxOld381QWqnTXOSoiH4+Dsd7cbvuFVH"
    "RuA8xeV4uHoexBabyRlKTKbBZog4NfQN5JxudxY1CU7SrOkjO8e8O7a14LCXpjxsd0xNZhdWh9nzVto1aojVIvTaHNfQ0Jyh"
    "zmrSW9oQ55ocRJcKZY7lSaC7q+AqmV4IhXw+eU030hgp0114inn/eK9veeKsMb7HA+Sc7kn2zBmQh9RYhqtb1ENgre9xO7um"
    "oxR3w4iPcUHU6tFlQOsCaZCHpg0FHGlQf6xvRjYOh/C8oS4kqL810H3cOHnXdGhGW81k02Pobdvoac0ZYAyhHwybTpJueNf5"
    "kCikwrXWsKaIyb5ZAK11VdByLe9t9IGGeR237WMw7ae+FdbNRbjRI9tehrycemrknAeBi8j1Jk/QOVVDLeGBQ7q9f3UfuoLo"
    "nw0qIP+/kn8BT6R3Sw==";

constexpr char glesClipPack[] =
    "AAAPeXicnVdbb9s2FGa2FitcoCiGoc8sBgTSani62ElcL8Ha9GEF+hBgj0VgMBLlCJUlQxcn7uAf11/WnUPqQt1sqAQUmIff"
    "+c6FPIcMIWRECHkC31P4fiNbsiQJcQgnIXw3JIIZIT/Dd/I9H6RjvBKKDgmITzbkIyi7oP4IK7/C99MhVWlzTRhJQSUGAgY0"
    "UvHJIcUXuc0I4BEoyjDIIZVnQiWDv+AUxnUIfCKc8ICZkRW5HmJHpXgBqjIt78GyJyROQ4LjaUPvGaQQc8Lg97vGWiMo/GJI"
    "ngPw3DsYL7sz4MPmbImRA18eA5o5kB4D2jnQ6AO+goCZ8DMEP5tn5G/F8wb/F2HBzYEf+oHI7woHEPjPMaCZAz/1AW+ITPeJ"
    "CCkV3qawZRgDloWW7/8vDT25fT8wcmMnZ6Tc5+ffft/yOPGjkNqmQXky2sTc8YXg3l/db6gXRCxdtMR+CMJRksaZk9LrwN+M"
    "/htRGFvuTClgYbWc+uHWqE/N+tSW0wxI6YbFPEw/hi5/VKRf/NCtgVyjPgXGPTgUsF2UpdodwP1wRS/pbEyT1J3ahg5eMTcK"
    "gx29yzyPx8Lr95mXO44z6rKUfb4FKurIxS7Kc51moe9F8TrPRcLWm4DH1gea8sc0i3ny+eK20gwih6WYuUtq6hAuhm3T7TJx"
    "eMhvomTRAbR0SDxLES0i3C7RoTwrbThEBxKZTy9mq+soiOIu4LTFu2Ypj30W9NAWaEENXvQR20VkFqCyLUQvNGRq/g2iVBP2"
    "Evg1lrBsq+epTx781LmnGi7qQiLlOByWcGpkb0tBtYQj5pDvsMi7VubfuB2jgUUJ3tcZzcGM5hFGazCjdYTRHsxoH2GcDmac"
    "HmGcDWacHWE8G8x41s/oco9lQTqU8bybcT/aw7GOfJeumR9qetXyLFoUM5RCVdmTxx39U6xrivCrrrQuH0taKCkFjquiH6FM"
    "TqHdUA0VVhmLXazNBc5R+TWUtTWfzs/Orfks0+npKdUk6i9qW/pCqrx50yotIJ9gqwa2vN1NRAMUtLeTqouXaOzkPeiqyato"
    "sx9tttF2P9puoJVrokepdZGUuniZ9ChV94xiye2LubqGVHRfzPKWKtDi1GzEgakugmLR96imuAoXR6b3nGFxmWwiPBqXYqIV"
    "dGNqTgzlEOOQBsWJdKEnl5sKJ/VhLGn0MVWXTHVJL46zirBriK4yvIuigC7NiynY3mBZwMksT99E2Z4cOLfrqXiNun0JQHjO"
    "u6vx7rpc4UHCDxOhrf4gLMNq+Ta3e30DeBnzleLb16G+SaJ6alq+mS3fQK3fN9Mq86b69jDYN0FUT82+5ghC+vxw/cSB/tSp"
    "qpR3u5731RtyaVnnUojWtOpVQ0+pNcOmCDVkZM0OiGqy98pnTcVahluBi9cpW4OKauLqil5g26XmLGvWN8KXprCBj6KGYeV1"
    "JJDjQkGnf3R5VT7tRLoxZLiQ8N8LvI/Ul/7/mqqTeQ==";

constexpr char glesNoClipPack[] =
    "AAAHUHiclVVNa9tAEB2nDQ06lFJKzwOFIBUfLPkjaY1zSS+5BXoMwWzllb2w0hqtVnUp/u3taCVbjiNbaGDEMnrvzQc7EgA4"
    "APCW/JL8E+QwhxgYZMAhBUEnSfGPBeZfZdBg7y0xBEVwRcRSEs5RrizF0BPggvzNOXBZmKYMHBLyR8qiCxJ57xzxc1WYpF7W"
    "8EDkBdE3VU8X56g9C4qoGwZLuO/S27HMBzvPDT0NCXBbuluR3zXgr9pETyUi702qM9nl05ecp1qoBIf+ALl21ikPhQ2sxHK1"
    "xkgqlk1fhUVCQUeyP8pk7i+RLESyxBneeGgSEak0rnCaxWvJ0+AHZnyTmZTrp9vnmilVyLJCdYYDDymCOQ9HGKVsea+kSqcN"
    "wJFHRbGMSkBDZWA+j1nGU8FkE3pQo610Pg9PCQ+9ChUQyuRNEH8HGRJEhzzhj0o3AYNXRYZSrB+SBd9Q97aScjQ/pcpcC9F0"
    "6pfpTe45fx0k079FFq7QLV56NlLGCwuZ5jgw3/eB+lVhKad5J7u5u/v5D577RYLpHrx9qeh3VvRbFIPOikGL4rCz4rBFcdRZ"
    "cdSiOO6sOG5RnHRWnJxWXPCIGZl1VbxpVtw6W7rWSiwwZiJxd9fXXvT5t0kJFxG6br2ueI3BeGw8nNGamuPbTSzao/261qm4"
    "1PwIa/dnzVIWE+Uww90d3lKCa/THpi7Z7piFz32bo1j2l3kPltMC+zu8h1+bitp/sYhr+6VxFD+CYhqH3+D/2trNvQ==";

constexpr char glesSingleClipPack[] =
    "AAAM8HicnVbfa9tIEN5cW671QynH0ecNhSC1xpUsW3HwJdw1fWihD4E+lmA20soVlSWjX4175G9vZ3ZX0kqyHNIFGe3uN998"
    "MzujNSFkRAh5DM8TeP4mJVmRjHiEkxieK5LAjJBH8Bz9VIPsGS+FoUciEpIt+QjGPpjfws5f8PxxyFT63BBGcjBJgYABjTR8"
    "fMjwufKZADwBQxkGOWTyVJgU8AuiMK5D4CMhIgBmRtbk8iF+dIrnYCrT8g48B2LF66zgeNKxewopxJwweP+vs9cJCp8UkucB"
    "XKmD8WJ/BkI4nJJYCvjiPqCtgPQ+oKOA1hDwJQTMhM4YdHZr5F9NeYf/m/DgK+D7YSDy+0IAAj/cB7QV8NMQ8IrIdB+JkHKh"
    "NocjwxiwLQx1/n927OTx/cZQzo5cUp/zs8WrkqdZmMTUsS3Ks9E25V4oFr6G669bGkQJy5e95TCGxVGWp4WX08so3I7+H1EY"
    "JfdmFLCwW0/DuLTaU7s9deS0AFK6ZSmP84+xz2+11W9h7LdAvtWeAuMdCIrYLily4wbgYbym53Q+plnuzxzLBFXMT+JoR2+K"
    "IOCpUP2uCJRwnFGf5ezLNVBRT27uozw1aRGHQZJuVC4yttlGPJ2+pzm/zYuUZ18W141llHgsx8ydU9uEcDFsh5arzOMxv0qy"
    "5R7g1ITEsxzRIsJyhYJUVvpwiA5WZD6DlK0vkyhJ9wFnPd4Ny3kasmiAtkILalAxROxUkU0BVZQQvbCQqfkcJbkh/GXwNpaw"
    "ojRV6lMOSYur5Bl1Eq3rMaLgOIAtCX26YWFsmE2lTWmVQ1DQJHRyu6Nvxb6hLf4wtYoJMZPCSMtrXQa4JqdwytRAg3XBUh9T"
    "ssQ5Gh9DNqdnszP3dHo2L0x6ckINifqHOlNzKU3evDEFkdSMA8kn2CHApqpsIupO0F5Pmuap0dhAA+imt3S0PYy2+2hnGO10"
    "0Fp3Dhj1+re2xR4eMGraW/PkD8XcdL+OHopZfhwqtKiarSiYpv+qzTCghiYV+rUw683mBBWPAzxYGudiYlR0Y2pPLHPZQkuH"
    "oiJ9aIX6UKFSv48ljTmm+patb5lVOesIp4Vo/N3VbzdJEtGV7SzA9xbbAiqzrr6JdjwKODttp+IYbYcSgHDFu2vx7vZJ4VHG"
    "DxOhrwNBzN2ettnpsLa5W8d8oWn78WBtgqidmp42t69t7g5rc906b7q27w/W5kptemruWkIQMqTDDzMPvk97TbX27vfzXXN1"
    "r+yFai30ZjSXCT2h0zl+FKGHrKL7BUQz+e2Vt0nDWofbgKs/BWwDJrqLiwu6wM8utedFt78RvpI+8C7qONYuJYEcVwYmfb1P"
    "VX2jinRjyHAh4b86vI/0P1i/AFLK9b0=";

constexpr char glesSingleNoClipPack[] =
    "AAACw3ichVJra8IwFL3uwaQfxtgvuLAvzRDpdC9w/aT/YoikmtZAbEqaFofst2+3MbqHnbtw03JyzrknJAAQAMAZ9Qn1JdQw"
    "gwI4SMjB+p3zD1/QUl0nqWjdWpweI3eoryEFQxMyGIMGRW38HDgm/W1zRfEErGmtyEBASVjoxRct/O5/pn8Nou48+v/ms7mp"
    "hSmlznF4F6Eog8KIuXTAUmbLAlOluR0dwDInMFD8TVc2TGS+kHmGMT4xrHKZarPyvJKvCiXMYIJWrG1lRPn6PB3thErPuW1M"
    "Y4wYEoK1mN9jang21kqbNuIDo0zcUoItuZ4V3KU5pA6ZZw2IVdUUuNZygSvihyzYBEi1n0X8xi/0fn2TJT3kSbkHOGMjJ5Ep"
    "foH4glE/Ym7jp99tvDtzuD97NO25KOT07p5qk+X7HX0Cl5WnIg==";

constexpr char glesCompactPack[] =
    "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";


constexpr char glesCompactVertexPack[] =
    "AAAQznicrVdbi9tGFD5JekNpS2jT0McDhSBtFFW+rTcYLyGE0LyZ3F6NVhpvJtHFjEa27Ca/vWXOjC62ZW9CKzBIM+f7zv3M"
    "GAAs0M8tAPgFliCAQwIvIYUIGJS0CgD/mAc6nh/ot4I5FLACgNsAcOcU4AEJ5xDBAmYQgIAAEsgN9NtT0PsE/QicDJwZcwF+"
    "BYBvTgF/JqDSFAEHrsQB4LubzVRBkAR8BhwkmfkbAHx/s7YQMoghA2G0nYzifROUEBikwGAGGem6o5Jzs5khxMBheZC526eg"
    "Kun34B1wYLCGt3AFBSxMNvUawF97mNtkqyqUDD4AgxAkcMggBYC7RuZpS/5e9aKqi0MJDGJ4DRy2wAzdU1NER5875GZVnK9I"
    "qwprRBGyjXtWF/R3yEFCABLYUeDdLuAD8jADeRT24ymTb3pU6M+oUppvqOrEfN8CuHXe7P1k/bFiIudZioOejyy3rFyKIpT4"
    "jrP126tiYf1tISImgRziUmQfWCh5lk5occXCPi55yeLXfMsm1ueJZRUpX2QiqfG44mw9saw42GSFtK94GvH0GqfY8x2shN/z"
    "6/dLLPIgWcZM9J/jUvDkFQszEeWTDmjvBDSXgWQnsP0TWJFlsoZW2DgLA+UzTtF3kKdY8FSShS/TiJWTDrmBg1khdXxW82LV"
    "JTNycBEHsi2YR4tZIIIk75IftuQLA/jI02gmeNIlf77LP8TVXAQR512y4z1uJcxKKYJnXHYa4ztt3jCLM9El1qvFBsq9kKVs"
    "lnUS9tsWqPiu5mHMlybCFieHBaVmluVcoWyS40rC1ZhcCh4xx5SsYLIQKRLU5qm0bZLFh9gfjQoHzyp5F9Wu3ry8xIvCcSbW"
    "Z8uimhcsiN6IIM1VxdgHFSODq5i5WgkGUSRYnu8ZoGhsFSkyWEX0TfYizgJpS1ay+AWT4Xvb8BgGF33HcVz8OhQ+Ms72FP4/"
    "cvT/B45Bw6Ejusp4hEnAU7uKke4lVfQ4bffU7t68pxqg0Ms61koWp/slQdJuBXLqMaXyGEqc4gknWjPHJXqyvEVRrF59PUlH"
    "Uox3xJkEkgkexDjFL2Kp09ImqVv1S1kGuywNSYdzNblzkJU+TmsHvM3B9kBNuZ2k0Ww+krV5v8rbYMc5WtvzrD3jXcNa+Tbc"
    "9c1UCxEPcaqFJ82ZpmZQXDc42dZu+F1NhuYwEiNVvWSotz3YPD8sXlofH4vEqNJ07rQsVYfTcUNbR1eFHu+EYMWEZCVOTZiu"
    "4/k7Wnn5HB9iz8X2wuUltpqnj2EmUiZwSl+2ZmoHQZ1D7VrYmiFr9C/Qtm1bC02xXzj46RPW3+PC2V242F/o+YXjEJUeGurZ"
    "NWlBpaoN8zaOi3qhh4+N315Z9d3n2qaavnAOafWLtylbLUIH2OQAf17sG0faMQnENadj0Bvhn5gEpW4mb+ui7/l+z9fPcDx8"
    "Mh6OegN/NLh4MvSH/SfnF+ORsbdOAlUqTtE2Np7RTPO2awcfqQDXy33Pd8hxNXU831FHnbalRUm+KLbdsjpDe68jzvT0J13l"
    "hix3kWhJ7xfCadWAfQK3vJsXK5wa/x6jbdzCM/S9nSg0FyTdOY1UO7UsztlePipnv85X5d5BrNsBOHAh4aWtTwkKlXndrl1T"
    "Tked0XVRbtp+NNc7NZUpm02DudW4qfrQ3O5IVGmtVttnQ+tKpzfp4qYg6TIIP75NM5EMy4tGTalKZ/9AOFBc3et0Mw5s+qYA"
    "6Ld1LVlf6ZpxuWn119KMQUXE2dpr/m+oy1rTfJWct+04r2rj18r4WnStodfxfNZoqXbpcqL+Kam7Sfsv1b+q+qzP";

QByteArray decodeShaderPack(QByteArrayView base64)
{
    return QByteArray::fromBase64(QByteArray::fromRawData(base64.data(), base64.size()));
}

QShader loadGlesShader(GlesShader shader)
{
    static constexpr auto packs = std::to_array<QByteArrayView>({
        glesVertexPack, glesBasicVertexPack, glesClipPack, glesNoClipPack,
        glesSingleClipPack, glesSingleNoClipPack, glesCompactPack, glesCompactPack,
        glesCompactVertexPack
    });
    static_assert(packs.size() == std::to_underlying(GlesShader::CompactVertex) + 1);
    thread_local std::array<QShader, packs.size()> cache;
    const auto index = std::to_underlying(shader);
    QShader &cached = cache[index];
    if (cached.isValid())
        return cached;
    auto result = QShader::fromSerialized(decodeShaderPack(packs[index]));
    if (shader == GlesShader::CompactAlpha) {
        const QShaderKey key(QShader::GlslShader, QShaderVersion(310, QShaderVersion::GlslEs));
        auto code = result.shader(key);
        auto glsl = code.shader();
        for (QByteArrayView sample : {"float glyph = sampleSlot(slot, v_uv).x", "float sdf = t.x",
                                     "float ds = sampleSlot(slot, v_uv - aux).x"}) {
            const auto offset = glsl.indexOf(sample);
            if (offset < 0)
                return {};
            glsl[offset + sample.size() - 1] = 'w';
        }
        code.setShader(glsl);
        result.setShader(key, code);
    }
    cached = std::move(result);
    return cached;
}

constexpr char vulkanVertexBase64[] =
    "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";
constexpr char vulkanFragmentBase64[] =
    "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";

QByteArray decodeVulkanSpirv(QByteArrayView base64, QByteArrayView sha)
{
    const QByteArray spirv = qUncompress(decodeShaderPack(base64));
    return QCryptographicHash::hash(spirv, QCryptographicHash::Sha256).toHex() == sha
            ? spirv : QByteArray();
}

QShader optimizedVulkanShader(QShader shader, bool vertex)
{
    const QShaderKey key(QShader::SpirvShader, QShaderVersion(100), QShader::StandardShader);
    QShaderCode code = shader.shader(key);
    const QByteArray sha = QCryptographicHash::hash(code.shader(), QCryptographicHash::Sha256).toHex();
    QByteArray spirv;
    if (vertex && sha == "e4f421f2dec85ea11cf1045af6ac28674013858e2ca9ab8dcf22ce8450636116") {
        static const QByteArray decoded = decodeVulkanSpirv(vulkanVertexBase64,
            "684bebf7c71cd99baa861ab3efea7d8bd84b9975f49e54e6864115d44c7e0473");
        spirv = decoded;
    } else if (!vertex && sha == "ab8b3626258e6956c5d118bc7ef37c515c9978a5648b1291696bbe3d84d77f69") {
        static const QByteArray decoded = decodeVulkanSpirv(vulkanFragmentBase64,
            "e19ebb5d4db2f93b8c2dfa29b0307aeff38c3a06a4bf4c346d0c01418464fe81");
        spirv = decoded;
    }
    if (spirv.isEmpty())
        return {};
    code.setShader(spirv);
    shader.setShader(key, code);
    return shader;
}

static bool isDistanceFieldText(const QSGMaterial *material)
{
    if (!material)
        return false;
    const auto &type = typeid(*material);
    return type == typeid(QSGDistanceFieldTextMaterial)
            || type == typeid(QSGDistanceFieldOutlineTextMaterial)
            || type == typeid(QSGDistanceFieldShiftedStyleTextMaterial)
            || type == typeid(QSGHiQSubPixelDistanceFieldTextMaterial)
            || type == typeid(QSGLoQSubPixelDistanceFieldTextMaterial);
}

struct QuadBlock {
    static constexpr quint32 Size = 32;
    static constexpr size_t MinQuads = 2 * Size;
    static constexpr quint32 InvalidRoot = std::numeric_limits<quint32>::max();
    static constexpr float MaxCoordinate = 0x1p20f;

    static constexpr float Limit = std::numeric_limits<float>::max();
    quint32 root = InvalidRoot;
    float left = Limit, top = Limit, right = -Limit, bottom = -Limit;

    static bool translation(const float *m)
    {
        return m[0] == 1 && m[5] == 1 && m[8] == 0 && m[9] == 0
                && m[1] == 0 && m[4] == 0 && m[3] == 0 && m[7] == 0 && m[11] == 0 && m[15] == 1
                && std::abs(m[12]) <= MaxCoordinate && std::abs(m[13]) <= MaxCoordinate;
    }

    bool include(quint32 slot, const float *matrix, std::span<const float, 4> rect, float pad = 0)
    {
        if ((root != InvalidRoot && root != slot) || !translation(matrix)
                || !std::ranges::all_of(rect, [](float v) { return std::abs(v) <= MaxCoordinate; }))
            return false;
        const float x = rect[0] + matrix[12];
        const float y = rect[1] + matrix[13];
        root = slot;
        left = std::min(left, x + std::min(0.f, rect[2]) - pad);
        top = std::min(top, y + std::min(0.f, rect[3]) - pad);
        right = std::max(right, x + std::max(0.f, rect[2]) + pad);
        bottom = std::max(bottom, y + std::max(0.f, rect[3]) + pad);
        return true;
    }

    bool includeGlyphs(const NodeStateRecord &state, const QSGGeometry *g, quint32 count, quint32 capacity)
    {
        using Point = QSGGeometry::TexturedPoint2D;
        if (!g || !count || quint32(g->vertexCount()) != count || count * sizeof(Point) != capacity
                || g->sizeOfVertex() != sizeof(Point)
                || g->attributes() != QSGGeometry::defaultAttributes_TexturedPoint2D().attributes)
            return false;
        float x1 = Limit, y1 = Limit, x2 = -Limit, y2 = -Limit;
        for (const auto &p : std::span(g->vertexDataAsTexturedPoint2D(), count)) {
            if (!(std::abs(p.x) <= MaxCoordinate && std::abs(p.y) <= MaxCoordinate))
                return false;
            x1 = std::min(x1, p.x);
            y1 = std::min(y1, p.y);
            x2 = std::max(x2, p.x);
            y2 = std::max(y2, p.y);
        }
        const float rect[] = { x1, y1, x2 - x1, y2 - y1 };
        return include(state.rootIndex, state.xform, rect);
    }

    bool include(const ClipRecord &c)
    {
        const float rect[] = { float(c.bbox.x()), float(c.bbox.y()),
                               float(c.bbox.width()), float(c.bbox.height()) };
        return c.rectangular && include(c.rootIndex, c.local.constData(), rect);
    }

    bool outside(const auto &roots, const float *view) const
    {
        if (root >= roots.size())
            return false;
        const auto *matrix = roots[root].abs.constData();
        if (!translation(matrix))
            return false;
        const auto offscreen = [](float a, float b, float offset, float scale, float bias) {
            constexpr float guard = 4;
            const float start = (a + offset - guard) * scale + bias;
            const float end = (b + offset + guard) * scale + bias;
            return (start > 1.01f && end > 1.01f) || (start < -1.01f && end < -1.01f);
        };
        return offscreen(top, bottom, matrix[13], view[5], view[13])
                || offscreen(left, right, matrix[12], view[0], view[12]);
    }

    static void extend(std::vector<QuadBlock> &blocks, size_t quads, auto &&include)
    {
        const size_t count = (quads + Size - 1) / Size;
        const size_t limit = std::min(count, blocks.size() + 128);
        blocks.reserve(count);
        while (blocks.size() < limit) {
            const size_t first = blocks.size() * Size;
            const size_t end = std::min(first + Size, quads);
            auto &block = blocks.emplace_back();
            for (size_t j = first; j < end; ++j) {
                if (!include(block, j)) {
                    block.root = InvalidRoot;
                    break;
                }
            }
        }
    }

    static bool trim(quint32 &base, quint32 &count, std::span<const quint8> hidden)
    {
        const quint32 end = base + count;
        while (base < end && hidden[base / Size])
            base += std::min(end - base, Size - base % Size);
        if (base >= end)
            return false;
        quint32 last = end;
        while (last > base && hidden[(last - 1) / Size])
            last = (last - 1) / Size * Size;
        count = last - base;
        return true;
    }
};

namespace MaliG72 {
constexpr quint64 VendorId = 0x13b5;
constexpr quint64 DeviceId = 0x62210030;
constexpr char DeviceName[] = "Mali-G72 MP3";
constexpr unsigned Units = 128;
constexpr unsigned Padding = 3 * Units;
constexpr unsigned MinWidth = 256;
constexpr float MaxHeight = 178;
constexpr auto Inset = [] consteval {
    std::array<quint8, 2049> inset{};
    constexpr unsigned reciprocal = (1u << 23) * Units;
    for (unsigned width = MinWidth; width < inset.size(); ++width) {
        const unsigned padded = width * Units + Padding;
        unsigned best = reciprocal % padded;
        for (unsigned step = reciprocal / padded + 1; ; ++step) {
            const unsigned span = (reciprocal - step / 8) / step;
            if (span + Units < padded)
                break;
            if (const unsigned error = reciprocal - step * span; error < best) {
                best = error;
                inset[width] = quint8(padded - span);
            }
            if (best <= step / 3)
                break;
        }
    }
    return inset;
}();
}

struct OpaqueInterior {
    quint32 index;
    qint8 axis = -2;
    bool pixelAligned = false;
    float start = 0;
    float size = 0;
    float marginScale = 0;
    bool operator==(const OpaqueInterior &) const = default;
};

[[nodiscard]] auto applyInteriors(std::span<PrimRecord> prims, std::span<OpaqueInterior> interiors)
{
    const auto swap = [prims, interiors] {
        for (auto &entry : interiors) {
            if (entry.axis < 0)
                continue;
            if (entry.marginScale)
                std::swap(prims[entry.index - 1].extra[2], entry.marginScale);
            auto &core = prims[entry.index];
            std::swap(core.rect[entry.axis], entry.start);
            std::swap(core.rect[entry.axis + 2], entry.size);
        }
    };
    swap();
    return qScopeGuard(swap);
}
#endif

struct RendererData {
    bool retryRequested = false;
    QList<quint32> passFormat;
    static constexpr quint32 UniformCacheLimit = 256 * 1024;
    QByteArray uniforms;

    QPoint clipOrigin;
    struct MaterialView {
        QPoint viewportOrigin, deviceOrigin;
        qreal pixelRatio = 0;
        bool inverted = false;
        bool operator==(const MaterialView &) const = default;
    } materialView;
#if defined(Q_OS_ANDROID)
    std::vector<OpaqueInterior> interiors;
    std::optional<bool> maliG72;
    std::vector<QuadBlock> blocks;
    std::vector<quint8> hidden;
#endif
};

struct ClipRange { quint32 clip, end; };
using ClipRanges = QVarLengthArray<ClipRange, 8>;

struct GlesVertexRecords : RendererData {
    std::unique_ptr<QRhiTexture> prims;
    std::unique_ptr<QRhiTexture> states;
    std::unique_ptr<QRhiTexture> roots;
    std::unique_ptr<QRhiSampler> sampler;
    using PipelinePair = std::array<std::unique_ptr<QRhiGraphicsPipeline>, 2>;
    struct PipelineSet { PipelinePair clipped, plain; };
    struct {
        PipelineSet standard, basic, singleSampler;
        PipelinePair compact, scissor, singleSamplerScissor;
    } pipelines;
    bool resolved = false;
    unsigned requiredPipelines = 0;
    bool sceneIsBasic = false;
    bool opaqueIsBasic = false;
    bool usesOnlyFirstSampler = false;
    bool usesScissor = false;
    ClipRanges scissors;
    bool clipIndicesMasked = false;
    QBitArray shaderClipRuns;
    QBitArray shaderClipStates;
    bool basicProgramsFailed = false;
    bool sceneIsCompact = false;
    bool compactProgramsFailed = false;
    bool storageStale = false;
    bool clipStorageStale = false;

    bool scissorOnly() const { return usesScissor && shaderClipRuns.isEmpty(); }

    void classifyMaterials(std::span<const quint32> order, std::span<const PrimRecord> prims,
                           std::span<const quint8> opaque)
    {
        opaqueIsBasic = !basicProgramsFailed;
        bool basic = opaqueIsBasic;
        bool compact = !compactProgramsFailed;
        bool singleTexture = !order.empty();
        for (const quint32 index : order) {
            if (!basic && !compact)
                break;
            const quint32 kindTex = prims[index].kindTex;
            const auto kind = MaterialKind(kindTex & 0xffu);
            using enum MaterialKind;
            const unsigned slot = (kindTex >> 8) & 0xfu;
            singleTexture &= kind == Texture && slot == 0;
            if (kind == FlatColor || kind == Slow)
                continue;
            if (kind != Texture) {
                basic = false;
                opaqueIsBasic &= !opaque[index];
                if (kind == RoundedRect)
                    continue;
                compact &= kind == AtlasTexture || kind == SdfText
                        || kind == SdfTextOutline || kind == SdfTextShifted;
            }
            compact &= slot < shaderTextureCount;
        }
        sceneIsBasic = basic;
        usesOnlyFirstSampler = basic && singleTexture;
        sceneIsCompact = !basic && compact;
    }
};

thread_local std::unordered_map<const Renderer *, GlesVertexRecords> glesRecords;

struct DeferredQuadPipelines : RendererData {
    quint64 arenaRequired = 0;
    unsigned required = 0;
    unsigned subpixelRequired = 0;
#if defined(Q_OS_ANDROID)
    std::vector<QuadBlock> clipBlocks;
    ClipRanges scissors;
#elif defined(Q_OS_WIN)
    QBitArray fragmentClips;
#endif
    bool simpleOpaque = false;
    bool failed = false;
    bool active = false;
    bool resolved = false;
};

thread_local std::unordered_map<const Renderer *, DeferredQuadPipelines> deferredQuadPipelines;

RendererData &rendererData(const Renderer *renderer, bool gles)
{
    return gles ? static_cast<RendererData &>(glesRecords[renderer]) : deferredQuadPipelines[renderer];
}

#if defined(Q_OS_ANDROID)
std::span<const quint8> hiddenBlocks(const Renderer *renderer, bool gles, size_t count)
{
    if (count < QuadBlock::MinQuads)
        return {};
    const auto &hidden = rendererData(renderer, gles).hidden;
    if (hidden.size() != (count + QuadBlock::Size - 1) / QuadBlock::Size)
        return {};
    return hidden;
}
#endif

bool canDeferQuadPipelines(const QRhi *rhi)
{
    constexpr std::array supported{QRhi::OpenGLES2, QRhi::Vulkan, QRhi::D3D11, QRhi::D3D12};
    return std::ranges::contains(supported, rhi->backend());
}

bool ensureShader(QShader &shader, QLatin1StringView path)
{
    if (!shader.isValid())
        shader = QSGMaterialShaderPrivate::loadShader(path);
    return shader.isValid();
}

void setPipelineShaders(QRhiGraphicsPipeline *ps, const QShader &vertex, const QShader &fragment)
{
    ps->setShaderStages({{QRhiShaderStage::Vertex, vertex}, {QRhiShaderStage::Fragment, fragment}});
}

void setPipelineTarget(QRhiGraphicsPipeline *ps, QRhiShaderResourceBindings *srb, const QSGRenderTarget &target)
{
    ps->setShaderResourceBindings(srb);
    ps->setRenderPassDescriptor(target.rpDesc);
    ps->setSampleCount(target.rt->sampleCount());
}

#if defined(Q_OS_WIN) && QT_CONFIG(opengl)
QShader specializedGlFragment(QShader fragment, bool subpixel)
{
    static_assert(quint32(MaterialKind::FlatColor) == 0 && quint32(MaterialKind::Texture) == 1
                  && quint32(MaterialKind::AtlasTexture) == 9 && shaderTextureCount == 8);
    const QShaderKey key(QShader::GlslShader, QShaderVersion(430), QShader::StandardShader);
    auto code = fragment.shader(key);
    auto glsl = code.shader();
    const auto hash = QCryptographicHash::hash(glsl, QCryptographicHash::Sha256).toHex();
    if (subpixel) {
        if (hash != "adf85a8f8e7ff57471812ed86cd0ddb7aab22e87dd1c270781b8520a9f66eb42")
            return {};
        auto *context = QOpenGLContext::currentContext();
        if (!context || context->isOpenGLES()
                || !context->hasExtension(QByteArrayLiteral("GL_EXT_nonuniform_qualifier")))
            return {};
        const auto start = glsl.indexOf("vec4 sampleSlot(");
        const auto end = glsl.indexOf("\n}", start);
        glsl.replace(start, end + 2 - start, "vec4 sampleSlot(uint slot, vec2 uv) { "
                     "return texture(textures[nonuniformEXT(min(slot, 7u))], uv); }");
        glsl.replace("#version 430\n", "#version 430\n#extension GL_EXT_nonuniform_qualifier : require\n");
    } else {
        if (hash != "b6a23ff376704e13b50d24bf462c5dd820fbc85621dc8bc96e19ffedc71678c3")
            return {};
        glsl.replace("if ((kind == 1u) || (kind == 9u))", "if (true)");
    }
    code.setShader(glsl);
    fragment.setShader(key, code);
    return fragment;
}
#endif

bool canSpecializeOpaqueQuads(const QRhi *rhi)
{
#if defined(Q_OS_WIN) && QT_CONFIG(opengl)
    return rhi->backend() == QRhi::OpenGLES2;
#else
    Q_UNUSED(rhi);
    return false;
#endif
}

struct DeferredPipelineBuilder {
    QRhi *rhi;
    SharedState *shared;
    const QSGRenderTarget &target;
    QRhiShaderResourceBindings *srb;
    quint64 passKey = 0;
    bool vertexClipping = false;
    bool curveUnified = false;
    bool arenaIcb = false;
    bool red = rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed);

    QShader shader(QLatin1StringView name, QLatin1StringView suffix) const
    {
        return QSGMaterialShaderPrivate::loadShader(
            ":/qt-project.org/scenegraph/shaders_ng/gpu/"_L1 + name
            + (shared->bindlessLayout ? "_bindless"_L1 : QLatin1StringView()) + suffix);
    }

    static constexpr QLatin1StringView uberquadFragmentSuffixes[2][2][2] = {
        {{"_a.frag.qsb"_L1, ".frag.qsb"_L1},
         {"_noclip_a.frag.qsb"_L1, "_noclip.frag.qsb"_L1}},
        {{"_subpixel_a.frag.qsb"_L1, "_subpixel.frag.qsb"_L1},
         {"_subpixel_noclip_a.frag.qsb"_L1, "_subpixel_noclip.frag.qsb"_L1}}};

    QShader quadFragment(bool noClip, bool subpixel) const
    {
        return shader("uberquad"_L1, uberquadFragmentSuffixes[subpixel][noClip][red]);
    }

    QRhiGraphicsPipeline *create(const QShader &vertex, const QShader &fragment,
                                 const QRhiVertexInputLayout &layout,
                                 QRhiGraphicsPipeline::Topology topology, bool opaque,
                                 bool subpixel = false, QRhiGraphicsPipeline::Flags flags = {},
                                 QRhiGraphicsPipeline::CompareOp depthOp = QRhiGraphicsPipeline::Less) const
    {
        if (!vertex.isValid() || !fragment.isValid())
            return nullptr;
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = !opaque;
        if (subpixel)
            blend.dstColor = QRhiGraphicsPipeline::OneMinusSrc1Color;

        const auto build = [&](const QShader &vs, const QShader &fs, QRhiGraphicsPipeline::Flags options) {
            auto pipeline = std::unique_ptr<QRhiGraphicsPipeline>(rhi->newGraphicsPipeline());
            pipeline->setFlags(options);
            pipeline->setTopology(topology);
            pipeline->setDepthTest(true);
            pipeline->setDepthWrite(opaque);
            pipeline->setDepthOp(depthOp);
            pipeline->setTargetBlends({blend});
            pipeline->setVertexInputLayout(layout);
            setPipelineShaders(pipeline.get(), vs, fs);
            setPipelineTarget(pipeline.get(), srb, target);
            return pipeline->create() ? pipeline.release() : nullptr;
        };
#if defined(Q_OS_ANDROID)
        if (!subpixel && !shared->bindlessLayout && rhi->backend() == QRhi::Vulkan) {
            const QShader vs = vertexClipping && !layout.bindingCount()
                    ? optimizedVulkanShader(vertex, true) : QShader();
            const QShader fs = red ? optimizedVulkanShader(fragment, false) : QShader();
            if (vs.isValid() || fs.isValid()) {
                const auto options = vs.isValid() && fs.isValid() ? flags | QRhiGraphicsPipeline::UsesScissor : flags;
                if (auto *pipeline = build(vs.isValid() ? vs : vertex, fs.isValid() ? fs : fragment, options))
                    return pipeline;
            }
        }
#endif
        return build(vertex, fragment, flags);
    }

    quint64 quadKey(bool opaque, bool noClip, bool subpixel, bool simpleOpaque = false) const
    {
        return passKey | (opaque ? 1u : 0u) | (noClip ? 0x80u : 0u)
                | (subpixel ? 2u : 0u) | (simpleOpaque ? 4u : 0u);
    }

#if defined(Q_OS_WIN) && QT_CONFIG(opengl)
    QRhiGraphicsPipeline *sharedAlphaPipeline(const QSGDefaultRenderContext *context) const
    {
        const bool layer = target.rt->resourceType() == QRhiResource::TextureRenderTarget;
        if (layer && static_cast<QRhiTextureRenderTarget *>(target.rt)->description().colorAttachmentCount() != 1)
            return nullptr;
        if (auto *cached = shared->quadPipelines.value(quadKey(false, true, true)))
            return cached;
        if (!layer || shared->quadPipelines.contains(quadKey(false, true, false))
                || context->distanceFieldAntialiasing() != QSGGlyphNode::HighQualitySubPixelAntialiasing)
            return nullptr;
        return quad(false, true, true);
    }
#endif

    QRhiGraphicsPipeline *quad(bool opaque, bool noClip, bool subpixel = false,
                               bool simpleOpaque = false) const
    {
        Q_ASSERT(!simpleOpaque || (opaque && noClip && !subpixel));
        const quint64 key = quadKey(opaque, noClip, subpixel, simpleOpaque);
        if (const auto found = shared->quadPipelines.constFind(key); found != shared->quadPipelines.cend())
            return found.value();

        const auto vertex = shader("uberquad"_L1, subpixel
                ? (vertexClipping ? "_subpixel.vert.qsb"_L1 : "_subpixel_fragclip.vert.qsb"_L1)
                : (vertexClipping ? ".vert.qsb"_L1 : "_fragclip.vert.qsb"_L1));
        const auto fragment = quadFragment(noClip, subpixel);
        QRhiGraphicsPipeline *pipeline = nullptr;
#if defined(Q_OS_WIN) && QT_CONFIG(opengl)
        if (simpleOpaque || (subpixel && noClip && !shared->bindlessLayout && rhi->backend() == QRhi::OpenGLES2))
            pipeline = create(vertex, specializedGlFragment(fragment, subpixel), {},
                              QRhiGraphicsPipeline::TriangleStrip, opaque, subpixel);
#endif
        if (!pipeline)
            pipeline = create(vertex, fragment, {}, QRhiGraphicsPipeline::TriangleStrip, opaque, subpixel);
        if (pipeline || subpixel)
            shared->quadPipelines.insert(key, pipeline);
        if (pipeline)
            qCDebug(lcGpuRenderer, "created quad pipeline on demand (opaque=%d noclip=%d subpixel=%d)",
                    opaque, noClip, subpixel);
        else if (subpixel)
            qCWarning(lcGpuRenderer, "Failed to create subpixel text pipeline; using grayscale AA");
        return pipeline;
    }

    QRhiGraphicsPipeline *arena(ArenaFamily family, unsigned topology, bool opaque, bool noClip) const
    {
        const bool curve = family == ArenaFamily::CurveFill || family == ArenaFamily::CurveStroke;
        if (curve)
            noClip = false;
        const quint64 key = passKey | 2u | (quint64(family) << 2) | (quint64(topology) << 5)
                | (quint64(opaque) << 6) | (noClip ? 0x80u : 0u);
        if (const auto found = shared->arenaPipelines.constFind(key); found != shared->arenaPipelines.cend())
            return found.value();

        using Attr = QRhiVertexInputAttribute;
        QRhiVertexInputLayout layout;
        layout.setBindings({{arenaStrideFor(family)}, {sizeof(quint32), QRhiVertexInputBinding::PerInstance}});
        QLatin1StringView name;
        using enum Attr::Format;
        using Field = std::pair<Attr::Format, quint32>;
        const auto describe = [&]<size_t N>(QLatin1StringView label, const Field (&fields)[N]) {
            name = label;
            std::array<Attr, N + 1> attributes;
            for (size_t i = 0; i < N; ++i) {
                const auto [format, offset] = fields[i];
                attributes[i] = {0, int(i), format, offset * quint32(sizeof(float))};
            }
            attributes[N] = {1, 7, UInt, 0};
            layout.setAttributes(attributes.cbegin(), attributes.cend());
        };
        switch (family) {
        case ArenaFamily::Color:
            describe("arenacolor"_L1, {{Float2, 0}, {UNormByte4, 2}});
            break;
        case ArenaFamily::Smooth:
            describe("arenasmooth"_L1, {{Float2, 0}, {UNormByte4, 2}, {Float2, 3}});
            break;
        case ArenaFamily::SmoothTexture:
            describe("arenasmoothtexture"_L1, {{Float2, 0}, {Float2, 2}, {Float2, 4}, {Float2, 6}});
            break;
        case ArenaFamily::CurveFill:
            if (curveUnified)
                describe("arenacurve"_L1, {{Float4, 0}, {Float4, 4}, {Float3, 8}});
            else
                describe("arenacurvefill"_L1, {{Float2, 0}, {Float3, 2}, {Float4, 5}, {Float2, 9}});
            break;
        case ArenaFamily::CurveStroke:
            describe("arenastroke"_L1, {{Float2, 0}, {Float2, 2}, {Float2, 4},
                                        {Float2, 6}, {Float3, 8}});
            break;
        }

        const auto vertex = shader(name, ".vert.qsb"_L1);
        const auto fragment = curve ? shader(name, ".frag.qsb"_L1) : quadFragment(noClip, false);
        auto *pipeline = create(vertex, fragment, layout,
            topology == 0 ? QRhiGraphicsPipeline::TriangleStrip : QRhiGraphicsPipeline::Triangles,
            opaque, false, arenaIcb ? QRhiGraphicsPipeline::UsesIndirectDraws : QRhiGraphicsPipeline::Flag{});
        if (pipeline) {
            shared->arenaPipelines.insert(key, pipeline);
            qCDebug(lcGpuRenderer, "created arena pipeline on demand (family=%u topology=%u opaque=%d noclip=%d)",
                    unsigned(family), topology, opaque, noClip);
        }
        return pipeline;
    }
};

#if defined(Q_OS_ANDROID) && QT_CONFIG(opengl)
bool supportsGles31(QRhi *rhi)
{
    const auto *handles = static_cast<const QRhiGles2NativeHandles *>(rhi->nativeHandles());
    const auto *context = handles ? handles->context : nullptr;
    return context && context->isOpenGLES() && context->format().version() >= std::pair{3, 1};
}
#endif

bool usesGlesOrderBuffer(const QRhiBuffer *buffer)
{
    return buffer && buffer->usage().testFlag(QRhiBuffer::VertexBuffer);
}

bool usesGlesRecords(const QRhi *rhi, [[maybe_unused]] const QRhiBuffer *order = nullptr)
{
#if defined(Q_OS_ANDROID)
    if (order)
        return usesGlesOrderBuffer(order);
    return rhi->backend() == QRhi::OpenGLES2
            && (rhi->resourceLimit(QRhi::MaxVertexStorageBuffers) < quadVertexStorageBlocks
                || rhi->resourceLimit(QRhi::MaxCombinedStorageBuffers) < quadCombinedStorageBlocks
                || !rhi->isFeatureSupported(QRhi::PushConstants)
                || rhi->resourceLimit(QRhi::MaxPushConstantsSize) < int(sizeof(quint32)));
#else
    Q_UNUSED(rhi);
    return false;
#endif
}

QRhiVertexInputLayout glesQuadLayout()
{
    QRhiVertexInputLayout layout;
    layout.setBindings({{sizeof(quint32), QRhiVertexInputBinding::PerInstance}});
    layout.setAttributes({{0, 0, QRhiVertexInputAttribute::UInt, 0}});
    return layout;
}

void setQuadBindings(QRhiShaderResourceBindings *srb, bool vertexClipping,
                     const Binding::TextureAndSampler *textures, QRhiBuffer *view = nullptr,
                     QRhiBuffer *prims = nullptr, QRhiBuffer *states = nullptr, QRhiBuffer *order = nullptr,
                     QRhiBuffer *clips = nullptr, QRhiBuffer *roots = nullptr, QRhiBuffer *gradients = nullptr)
{
    const auto both = Binding::VertexStage | Binding::FragmentStage;
    srb->setBindings({
        Binding::uniformBuffer(0, Binding::VertexStage, view),
        Binding::bufferLoad(2, both, prims),
        Binding::bufferLoad(3, both, states),
        Binding::bufferLoad(4, Binding::VertexStage, order),
        Binding::bufferLoad(5, vertexClipping ? both : Binding::FragmentStage, clips),
        Binding::bufferLoad(6, Binding::VertexStage, roots),
        Binding::sampledTextures(7, Binding::FragmentStage, shaderTextureCount, textures),
        Binding::bufferLoad(gradientBufferBinding, Binding::FragmentStage, gradients)
    });
}

#if defined(Q_OS_ANDROID)
struct StartupProgram
{
    QByteArray binary;
    bool red = true;
    std::atomic<QRhi::Implementation> readyFor = QRhi::Null;

#if QT_CONFIG(opengl)
    static bool compatibleGles(QRhi *rhi)
    {
        return rhi && usesGlesRecords(rhi) && rhi->isFeatureSupported(QRhi::PipelineCacheDataLoadSave)
                && supportsGles31(rhi);
    }

    void compileGles(QOffscreenSurface *surface, const QSurfaceFormat &format,
                     const std::atomic_bool *quickItemSeen, QThread *extra)
    {
        if (QThread::currentThread()->isInterruptionRequested())
            return;
        QRhiGles2InitParams params;
        params.fallbackSurface = surface;
        params.format = format;
        const std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::OpenGLES2, &params, QRhi::EnablePipelineCacheDataSave));
        if (!compatibleGles(rhi.get()) || !Renderer::isSupported(rhi.get(), QSGRendererInterface::RenderMode2D)
                || QThread::currentThread()->isInterruptionRequested())
            return;
        const bool compact = !quickItemSeen;
        const bool launchExtra = extra && quickItemSeen && !quickItemSeen->load(std::memory_order_relaxed);
        if (launchExtra) {
            extra->start(QThread::LowPriority);
            if (QThread::currentThread()->isInterruptionRequested())
                extra->requestInterruption();
        }
        red = rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed);
        const auto vs = loadGlesShader(compact ? GlesShader::CompactVertex : GlesShader::BasicVertex);
        const auto fs = loadGlesShader(!compact ? GlesShader::NoClip
                                               : red ? GlesShader::Compact : GlesShader::CompactAlpha);
        compile(rhi.get(), vs, fs);
        if (launchExtra)
            extra->wait();
    }
#endif

#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
    void compileVulkan()
    {
        QVulkanInstance instance;
        instance.setFlags(QVulkanInstance::NoDebugOutputRedirect);
        instance.setExtensions(QRhiVulkanInitParams::preferredInstanceExtensions());
        if (!instance.create() || QThread::currentThread()->isInterruptionRequested())
            return;
        QRhiVulkanInitParams params;
        params.inst = &instance;
        const std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::Vulkan, &params, QRhi::EnablePipelineCacheDataSave));
        if (!rhi || !Renderer::isSupported(rhi.get(), QSGRendererInterface::RenderMode2D)
                || !rhi->isFeatureSupported(QRhi::PipelineCacheDataLoadSave)
                || rhi->isFeatureSupported(QRhi::BindlessResourceArrays)
                || !rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed)
                || rhi->resourceLimit(QRhi::MaxVertexStorageBuffers) <= quadVertexStorageBlocks
                || rhi->resourceLimit(QRhi::MaxCombinedStorageBuffers) <= quadCombinedStorageBlocks)
            return;
        const auto vs = optimizedVulkanShader(QSGMaterialShaderPrivate::loadShader(
                ":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad.vert.qsb"_L1), true);
        const auto fs = optimizedVulkanShader(QSGMaterialShaderPrivate::loadShader(
                ":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad_noclip.frag.qsb"_L1), false);
        compile(rhi.get(), vs, fs);
    }
#endif

    void compile(QRhi *rhi, const QShader &vs, const QShader &fs)
    {
        if (!vs.isValid() || !fs.isValid())
            return;

        const std::unique_ptr<QRhiTexture> texture(rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1), 1,
                                                                  QRhiTexture::RenderTarget));
        if (!texture->create())
            return;
        std::unique_ptr<QRhiRenderPassDescriptor> pass;
        const std::unique_ptr<QRhiTextureRenderTarget> target(rhi->newTextureRenderTarget({texture.get()}));
        pass.reset(target->newCompatibleRenderPassDescriptor());
        if (!pass)
            return;
        target->setRenderPassDescriptor(pass.get());
        const std::unique_ptr<QRhiShaderResourceBindings> srb(rhi->newShaderResourceBindings());
        const bool vk = rhi->backend() == QRhi::Vulkan;
        if (vk) {
            const std::array<Binding::TextureAndSampler, shaderTextureCount> textures{};
            setQuadBindings(srb.get(), true, textures.data());
        }
        if (!target->create() || !srb->create())
            return;
        const std::unique_ptr<QRhiGraphicsPipeline> pipeline(rhi->newGraphicsPipeline());
        pipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
        if (vk) {
            pipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
            pipeline->setDepthTest(true);
            pipeline->setDepthOp(QRhiGraphicsPipeline::Less);
            pipeline->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend{ .enable = true } });
        } else {
            pipeline->setVertexInputLayout(glesQuadLayout());
        }
        setPipelineShaders(pipeline.get(), vs, fs);
        pipeline->setShaderResourceBindings(srb.get());
        pipeline->setRenderPassDescriptor(pass.get());
        if (QThread::currentThread()->isInterruptionRequested() || !pipeline->create())
            return;
        binary = rhi->pipelineCacheData();
        if (!binary.isEmpty())
            readyFor.store(rhi->backend(), std::memory_order_release);
    }

    void seed(QRhi *rhi, QRhiResourceUpdateBatch *rub)
    {
        const auto backend = rhi->backend();
        if (readyFor.load(std::memory_order_acquire) != backend
                || red != rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed)
                || readyFor.exchange(QRhi::Null, std::memory_order_acquire) != backend)
            return;

        const auto data = std::move(binary);
        if (backend == QRhi::Vulkan) {
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
            if (!rub || !rhi->isFeatureSupported(QRhi::PipelineCacheDataLoadSave))
                return;
            const auto *impl = QRhiResourceUpdateBatchPrivate::get(rub)->rhi;
            if (static_cast<const QRhiVulkan *>(impl)->pipelineCache)
                return;
#else
            Q_UNUSED(rub);
            return;
#endif
        } else {
#if QT_CONFIG(opengl)
            if (!compatibleGles(rhi) || !rhi->pipelineCacheData().isEmpty())
                return;
#else
            return;
#endif
        }
        rhi->setPipelineCacheData(data);
        qCDebug(lcGpuRenderer, "Seeded %s startup program (%lld bytes)", rhi->backendName(), qint64(data.size()));
    }
};

Q_APPLICATION_STATIC(std::shared_ptr<StartupProgram>, startupProgram,
                     std::make_shared<StartupProgram>())
Q_APPLICATION_STATIC(std::shared_ptr<StartupProgram>, compactProgram,
                     std::make_shared<StartupProgram>())

class GpuStartup final : public QObject
{
public:
    explicit GpuStartup(QCoreApplication *app) : QObject(app)
    {
        app->installEventFilter(this);
        QMetaObject::invokeMethod(this, [this] {
            if (waitingForEngine)
                retire();
        }, Qt::QueuedConnection);
    }

    ~GpuStartup() override { stop(); }

private:
    void retire()
    {
        parent()->removeEventFilter(this);
        deleteLater();
    }

    void cancel() const
    {
        if (worker)
            worker->requestInterruption();
        if (extra)
            extra->requestInterruption();
    }

    void stop()
    {
        cancel();
        if (worker)
            worker->wait();
        surface.reset();
        extraSurface.reset();
    }

    bool eventFilter(QObject *obj, QEvent *event) override
    {
        if (event->type() == QEvent::Show && worker && qobject_cast<QQuickWindow *>(obj)) {
            parent()->removeEventFilter(this);
            cancel();
        } else if (event->type() == QEvent::ChildAdded) {
            if (waitingForEngine && qobject_cast<QQmlEngine *>(obj)) {
                waitingForEngine = false;
                start();
                if (!worker)
                    retire();
            } else if (extra && obj->isQuickItemType()) {
                quickItemSeen.store(true, std::memory_order_relaxed);
            }
        }
        return false;
    }

    void start()
    {
        if (!qobject_cast<QGuiApplication *>(parent()) || QCoreApplication::startingUp()
                || qgetenv("QSG_RENDERER") != "gpu"
                || !qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER"))
            return;

        const auto backend = QSGRhiSupport::instance_internal()->rhiBackend();
        const bool vk = backend == QRhi::Vulkan;
        if (!vk && backend != QRhi::OpenGLES2)
            return;
        const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        const auto cachePath = cacheDir + QStringLiteral("/qtpipelinecache-")
                + QSysInfo::buildAbi() + (vk ? QStringLiteral("/qqpc_vulkan") : QStringLiteral("/qqpc_opengl"));
        if (!cacheDir.isEmpty() && QFileInfo(cachePath).size() > 0)
            return;

        if (vk) {
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
            worker.reset(QThread::create(&StartupProgram::compileVulkan, *startupProgram));
#endif
        } else {
#if QT_CONFIG(opengl)
            auto format = QSurfaceFormat::defaultFormat();
            format.setRenderableType(QSurfaceFormat::OpenGLES);
            format.setVersion(3, 1);
            qCDebug(lcGpuRenderer, "Starting GLES startup program");
            surface.reset(QRhiGles2InitParams::newFallbackSurface(format));
            if (!surface || !surface->isValid())
                return;
            extraSurface.reset(QRhiGles2InitParams::newFallbackSurface(format));
            if (extraSurface && extraSurface->isValid())
                extra.reset(QThread::create(&StartupProgram::compileGles, *compactProgram,
                                            extraSurface.get(), extraSurface->format(), nullptr, nullptr));
            worker.reset(QThread::create(&StartupProgram::compileGles, *startupProgram,
                                         surface.get(), surface->format(), &quickItemSeen, extra.get()));
#endif
        }
        if (worker) {
            connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, &GpuStartup::stop);
            connect(worker.get(), &QThread::finished, this, &QObject::deleteLater);
            worker->start();
        }
    }

    bool waitingForEngine = true;
    std::atomic_bool quickItemSeen = false;
    std::unique_ptr<QOffscreenSurface> surface, extraSurface;
    std::unique_ptr<QThread> worker, extra;
};

void watchGpuStartup()
{
    if (auto *app = QCoreApplication::instance(); app && QThread::isMainThread())
        new GpuStartup(app);
}
Q_COREAPP_STARTUP_FUNCTION(watchGpuStartup)
#endif

QRhiGraphicsPipeline *createGlesQuad(const DeferredPipelineBuilder &builder,
                                     const GlesVertexRecords &records, unsigned index, bool simple)
{
    const bool basic = simple || records.sceneIsBasic;
    const bool compact = records.sceneIsCompact;
    const bool scissor = index < 2 && (records.usesScissor || compact);
    const bool clips = index < 2 && !scissor;
    const auto vertex = loadGlesShader(basic ? GlesShader::BasicVertex
            : compact ? GlesShader::CompactVertex : GlesShader::Vertex);
    const auto fragment = [&] {
        if (basic) {
            if (records.usesOnlyFirstSampler)
                return loadGlesShader(clips ? GlesShader::SingleClip : GlesShader::SingleNoClip);
            return loadGlesShader(clips ? GlesShader::Clip : GlesShader::NoClip);
        }
        if (compact)
            return loadGlesShader(builder.red ? GlesShader::Compact : GlesShader::CompactAlpha);
        return builder.quadFragment(!clips, false);
    };
    using PS = QRhiGraphicsPipeline;
    return builder.create(vertex, fragment(), glesQuadLayout(), PS::TriangleStrip, index % 2 == 0,
                          false, scissor ? PS::UsesScissor : PS::Flags{}, PS::LessOrEqual);
}

bool patchPlainRect(const QSGGeometryNode &node, PrimRecord &prim, DirtyRange &dirty, quint32 index)
{
    if (typeid(node) != typeid(QSGDefaultInternalRectangleNode))
        return false;
    const auto &rect = static_cast<const QSGDefaultInternalRectangleNode &>(node);
    const QSGGeometry *geometry = rect.geometry();
    const QSGMaterial *material = rect.activeMaterial();
    if (rect.hasGradient() || rect.penWidth() != 0 || rect.topLeftRadius() != 0
            || rect.topRightRadius() != 0 || rect.bottomLeftRadius() != 0 || rect.bottomRightRadius() != 0
            || !geometry || geometry->drawingMode() != QSGGeometry::DrawTriangleStrip
            || geometry->vertexCount() != 4
            || (geometry->indexCount() != 0 && geometry->indexCount() != 4)
            || geometry->sizeOfVertex() != sizeof(QSGGeometry::ColoredPoint2D)
            || geometry->attributes() != QSGGeometry::defaultAttributes_ColoredPoint2D().attributes
            || !material || typeid(*material) != typeid(QSGVertexColorMaterial)) {
        return false;
    }

    const auto *vertices = geometry->vertexDataAsColoredPoint2D();
    std::array<quint16, 4> order{0, 1, 2, 3};
    if (geometry->indexCount()) {
        if (geometry->indexType() != QSGGeometry::UnsignedShortType)
            return false;
        std::copy_n(geometry->indexDataAsUShort(), order.size(), order.begin());
    }
    if (std::ranges::any_of(order, [](quint16 i) { return i >= 4; }))
        return false;
    const auto &a = vertices[order[0]];
    const auto &b = vertices[order[1]];
    const auto &c = vertices[order[2]];
    const auto &d = vertices[order[3]];
    const bool vertical = a.x == b.x && a.y == c.y && d.x == c.x && d.y == b.y;
    const bool horizontal = a.x == c.x && a.y == b.y && d.x == b.x && d.y == c.y;
    if (!vertical && !horizontal)
        return false;

    const auto pack = [](const QSGGeometry::ColoredPoint2D &vertex) {
        return quint32(vertex.r) | (quint32(vertex.g) << 8) | (quint32(vertex.b) << 16)
                | (quint32(vertex.a) << 24);
    };
    const quint32 color = pack(a);
    if (pack(b) != color || pack(c) != color || pack(d) != color)
        return false;
    const auto [left, right] = std::minmax(b.x, c.x);
    const auto [top, bottom] = std::minmax(b.y, c.y);
    const float w = right - left;
    const float h = bottom - top;
    if (!(w > 0 && h > 0) || !qIsFinite(w) || !qIsFinite(h))
        return false;
    const quint32 kindTex = (prim.kindTex & ~BaseOpaqueBit)
            | ((color >> 24) == 255 ? BaseOpaqueBit : 0);
    const std::array updated{left, top, w, h};
    if (prim.kindTex != kindTex || prim.color != color || !std::ranges::equal(prim.rect, updated)) {
        prim.kindTex = kindTex;
        prim.color = color;
        std::ranges::copy(updated, prim.rect);
        dirty.add(index);
    }
    return true;
}

bool ensureRecordTexture(QRhi *rhi, std::unique_ptr<QRhiTexture> &texture,
                         size_t count, int recordBytes, bool &changed)
{
    const int oldHeight = texture ? texture->pixelSize().height() : 0;
    if (oldHeight > 0 && count <= size_t(oldHeight) * RecordsPerRow)
        return true;
    const int maxSize = rhi->resourceLimit(QRhi::TextureSizeMax);
    const int width = RecordsPerRow * (recordBytes / 16);
    if (width > maxSize || count > size_t(maxSize) * RecordsPerRow)
        return false;
    const int height = qMax(1, int((count + RecordsPerRow - 1) / RecordsPerRow));
    auto replacement = std::unique_ptr<QRhiTexture>(rhi->newTexture(QRhiTexture::RGBA32UI,
            {width, qMin(maxSize, qMax(height, 2 * oldHeight))}, 1));
    if (!replacement->create())
        return false;
    texture = std::move(replacement);
    changed = true;
    return true;
}

using RecordUploads = QVarLengthArray<QRhiTextureUploadEntry, 8>;

void appendRecordUploads(RecordUploads &entries, std::span<const std::byte> data,
                         quint32 first, quint32 count, int recordBytes,
                         const quint32 *overrideClip, const QBitArray &shaderClipStates)
{
    const int texelsPerRecord = recordBytes / 16;
    while (count) {
        const int col = first % RecordsPerRow;
        const int row = first / RecordsPerRow;
        const int rows = col == 0 && count >= RecordsPerRow ? int(count / RecordsPerRow) : 1;
        const int width = rows > 1 ? RecordsPerRow : qMin(int(count), RecordsPerRow - col);
        const int records = width * rows;
        const auto bytes = data.subspan(size_t(first) * recordBytes, size_t(records) * recordBytes);
        QByteArray payload(reinterpret_cast<const char *>(bytes.data()), qsizetype(bytes.size()));
        if (overrideClip) {
            Q_ASSERT(recordBytes == sizeof(NodeStateRecord));
            char *dst = payload.data();
            for (int i = 0; i < records; ++i) {
                if (shaderClipStates.isEmpty() || !shaderClipStates.testBit(first + i))
                    memcpy(dst + size_t(i) * recordBytes + offsetof(NodeStateRecord, clipIndex),
                           overrideClip, sizeof(*overrideClip));
            }
        }
        QRhiTextureSubresourceUploadDescription upload(payload);
        upload.setSourceSize({width * texelsPerRecord, rows});
        upload.setDestinationTopLeft({col * texelsPerRecord, row});
        entries.append({0, 0, upload});
        first += records;
        count -= records;
    }
}

void uploadRecordChanges(QRhiResourceUpdateBatch *rub, QRhiTexture *texture, QRhiBuffer *buffer,
                         std::span<const std::byte> data, int recordBytes, DirtyRange &ranges,
                         bool full, const quint32 *overrideClip = nullptr,
                         const QBitArray &shaderClipStates = {})
{
    const size_t count = data.size() / recordBytes;
    if (!count || (!full && !ranges.isValid()))
        return;
    RecordUploads entries;
    const auto upload = [&](quint32 first, quint32 last) {
        const quint32 prefix = first % RecordsPerRow;
        const quint32 suffix = RecordsPerRow - 1 - last % RecordsPerRow;
        if (first / RecordsPerRow != last / RecordsPerRow
                && prefix + suffix <= RecordsPerRow / 8 && last + suffix < count) {
            first -= prefix;
            last += suffix;
        }
        const quint32 length = last - first + 1;
        const qsizetype before = entries.size();
        appendRecordUploads(entries, data, first, length, recordBytes, overrideClip, shaderClipStates);
        if (buffer) {
            const size_t offset = size_t(first) * recordBytes;
            const auto bytes = data.subspan(offset, size_t(length) * recordBytes);
            if (entries.size() == before + 1 && bytes.size() > QRhiBufferDataPrivate::SMALL_DATA_SIZE)
                rub->uploadStaticBuffer(buffer, quint32(offset), entries.back().description().data());
            else
                rub->uploadStaticBuffer(buffer, quint32(offset), quint32(bytes.size()), bytes.data());
        }
    };
    if (full)
        upload(0, quint32(count - 1));
    else
        ranges.forEachRange(upload, quint32(count - 1));
    if (!entries.isEmpty()) {
        QRhiTextureUploadDescription description;
        description.setEntries(entries.cbegin(), entries.cend());
        rub->uploadTexture(texture, description);
    }
}
}

struct GraphicsTable {
    explicit GraphicsTable(int scenes) : sceneSlots(scenes) {}
    std::unique_ptr<QRhiShaderResourceBindings> srb;
    QBitArray sceneSlots;
    QSGAreaAllocator textureSlots { QSize(texturesPerPage, 1) };
    const Renderer *exclusiveOwner = nullptr;
    qsizetype uploadedSamplers = 0;
};

static GraphicsTable *createGraphicsTable(SharedState *shared)
{
    auto table = std::make_unique<GraphicsTable>(shared->scenesPerTable);
    table->srb.reset(shared->rhi->newShaderResourceBindings());
    const int n = shared->scenesPerTable;
    const auto both = Binding::VertexStage | Binding::FragmentStage;
    table->srb->setBindings({
        Binding::resourceArray(0, Binding::VertexStage, Binding::UniformBuffer, n),
        Binding::resourceArray(2, both, Binding::BufferLoad, n * sceneStorageBufferCount),
        Binding::resourceArray(7, Binding::FragmentStage, Binding::Texture, texturesPerPage),
        Binding::resourceArray(9, Binding::FragmentStage, Binding::Sampler, samplerCapacity)
    });
    if (!table->srb->create())
        return nullptr;
    shared->graphicsTables.append(table.get());
    return table.release();
}

static void initBindlessLayout(SharedState *shared)
{
    static const bool requested = qgetenv("QSG_GPU_BINDLESS") != "0";
    QRhi *rhi = shared->rhi;
    if (usesGlesRecords(rhi))
        shared->bindlessDisabledReason = "GLES uses fixed texture bindings";
    else if (!requested)
        shared->bindlessDisabledReason = "QSG_GPU_BINDLESS=0";
    else if (texSlotsPerSet == 1)
        shared->bindlessDisabledReason = "QSG_GPU_STRICT_TEXTURING";
    else if (!rhi->isFeatureSupported(QRhi::BindlessResourceArrays))
        shared->bindlessDisabledReason = "QRhi::BindlessResourceArrays unsupported";
    else if (!rhi->isFeatureSupported(QRhi::PushConstants))
        shared->bindlessDisabledReason = "QRhi::PushConstants unsupported";
    else if (rhi->resourceLimit(QRhi::MaxPushConstantsSize) < 3 * int(sizeof(quint32))
             || rhi->resourceLimit(QRhi::MaxBindlessSampledTextures) < texturesPerPage
             || rhi->resourceLimit(QRhi::MaxBindlessSamplers) < samplerCapacity
             || rhi->resourceLimit(QRhi::MaxBindlessResourceArrays) < 4
             || rhi->resourceLimit(QRhi::MaxBindlessUniformBuffers) < 1
             || rhi->resourceLimit(QRhi::MaxBindlessStorageBuffers) < sceneStorageBufferCount)
        shared->bindlessDisabledReason = "limits too low";
    else {
        const int storageScenes = rhi->resourceLimit(QRhi::MaxBindlessStorageBuffers) / sceneStorageBufferCount;
        shared->scenesPerTable = std::min({ 256, rhi->resourceLimit(QRhi::MaxBindlessUniformBuffers),
                                            storageScenes });
        if (GraphicsTable *table = createGraphicsTable(shared)) {
            shared->bindlessLayout = table->srb.get();
            shared->bindlessDisabledReason = nullptr;
        } else {
            shared->bindlessDisabledReason = "resource array layout unavailable";
        }
    }
}

bool Renderer::isSupported(QRhi *rhi, QSGRendererInterface::RenderMode renderMode)
{
    if (!rhi || renderMode != QSGRendererInterface::RenderMode2D || rhi->backend() == QRhi::D3D11)
        return false;

#if defined(Q_OS_ANDROID) && QT_CONFIG(opengl)
    if (rhi->backend() == QRhi::OpenGLES2 && !supportsGles31(rhi))
        return false;
#endif

    if (!rhi->isFeatureSupported(QRhi::Compute) || !rhi->isFeatureSupported(QRhi::Instancing))
        return false;

    const bool gles = usesGlesRecords(rhi);
    if (!gles && (!rhi->isFeatureSupported(QRhi::PushConstants)
            || rhi->resourceLimit(QRhi::MaxPushConstantsSize) < int(sizeof(quint32))))
        return false;

    if (!qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER"))
        return false;

    if (gles && (!rhi->isTextureFormatSupported(QRhiTexture::RGBA32UI)
                 || rhi->resourceLimit(QRhi::TextureSizeMax) < 5 * RecordsPerRow))
        return false;

    if ((!gles && rhi->resourceLimit(QRhi::MaxVertexStorageBuffers) < quadVertexStorageBlocks)
            || rhi->resourceLimit(QRhi::MaxFragmentStorageBuffers) < quadFragmentStorageBlocks
            || rhi->resourceLimit(QRhi::MaxCombinedStorageBuffers)
                    < (gles ? quadFragmentStorageBlocks : quadCombinedStorageBlocks)
            || rhi->resourceLimit(QRhi::MaxStorageBufferBindings) <= gradientBufferBinding)
        return false;

    return true;
}

static QHash<QSGDefaultRenderContext *, SharedState *> g_sharedStates;
static QMutex g_sharedStatesMutex;

SharedState *acquireSharedState(QSGDefaultRenderContext *ctx, QRhi *rhi)
{
    QMutexLocker lock(&g_sharedStatesMutex);
    SharedState *&s = g_sharedStates[ctx];
    if (!s)
        s = new SharedState;
    if (s->rhi != rhi) {
        s->destroyGpuObjects();
        s->rhi = rhi;
        s->infoLogged = false;
        initBindlessLayout(s);
    }
    ++s->refCount;
    return s;
}

void releaseSharedState(QSGDefaultRenderContext *ctx, SharedState *s)
{
    QMutexLocker lock(&g_sharedStatesMutex);
    if (--s->refCount == 0) {
        s->destroyGpuObjects();
        g_sharedStates.remove(ctx);
        delete s;
    }
}

void SharedState::destroyGpuObjects()
{
    deleteAllAndClear(quadPipelines, arenaPipelines);
    deleteAndNull(bindlessCullPipeline, cullTable);
    cullTableOwner = nullptr;
    bindlessCullAttempted = false;
    deleteAndNull(layerAtlas);
    deleteAllAndClear(graphicsTables);
    bindlessSamplers.clear();
    bindlessLayout = nullptr;
    vs = fs = fsNoClip = {};
    subpixelVs = subpixelFs = subpixelFsNoClip = {};
    deleteAndNull(cullFlagsPipeline, cullScanPipeline, cullScatterPipeline);
    deleteAllAndClear(samplers);
    deleteAndNull(dummyTexture);
    dummyTextureUploaded = false;
    ++generation;
}

Renderer::Renderer(QSGDefaultRenderContext *ctx, QSGRendererInterface::RenderMode renderMode)
    : QSGRenderer(ctx)
    , m_context(ctx)
{
    Q_UNUSED(renderMode);
#if defined(Q_OS_ANDROID) || defined(Q_OS_WIN)
    [[maybe_unused]] static const bool layerAtlasDefaulted = [] {
        if (!qEnvironmentVariableIsSet("QSG_GPU_LAYER_ATLAS"))
            qputenv("QSG_GPU_LAYER_ATLAS", "0");
        return true;
    }();
#endif
    m_rhi = m_context->rhi();
    static std::atomic<quint32> generationSeed{ 0 };
    m_contentGeneration = quint64(generationSeed.fetch_add(1, std::memory_order_relaxed) + 1) << 32;
    Q_ASSERT(m_rhi);
    const bool gles = usesGlesRecords(m_rhi);
    m_subpixelTextSupported = !gles && m_context->supportsSubpixelTextQuads();
    m_shared = acquireSharedState(ctx, m_rhi);
    m_vertexClipping = !gles && (m_shared->bindlessLayout
            || (m_rhi->resourceLimit(QRhi::MaxVertexStorageBuffers) > quadVertexStorageBlocks
                && m_rhi->resourceLimit(QRhi::MaxCombinedStorageBuffers) > quadCombinedStorageBlocks));
    m_sharedGeneration = m_shared->generation;

    m_arenaSupported = !gles && arenaRequested() && m_rhi->isFeatureSupported(QRhi::BaseInstance);

    const int storageBufferBindings = m_rhi->resourceLimit(QRhi::MaxStorageBufferBindings);
    const QByteArray cull = qgetenv("QSG_GPU_CULL");
    m_cullEnabled = !gles && cull != "0"
            && m_rhi->isFeatureSupported(QRhi::DrawIndirect)
            && storageBufferBindings > cullChunkBufferBinding;
    bool thresholdOk = false;
    const quint32 threshold = qgetenv("QSG_GPU_CULL_THRESHOLD").toUInt(&thresholdOk);
    m_cullThreshold = thresholdOk ? threshold : 4096;
#if defined(Q_OS_ANDROID)
    if (m_cullEnabled && cull.isEmpty() && !thresholdOk && !m_shared->bindlessLayout
            && m_rhi->backend() == QRhi::Vulkan) {
        const auto driver = m_rhi->driverInfo();
        if (driver.vendorId == MaliG72::VendorId && driver.deviceId == MaliG72::DeviceId)
            m_cullEnabled = false;
    }
#endif
    m_arenaMdiEnabled = qgetenv("QSG_GPU_MDI") != "0"
            && m_rhi->isFeatureSupported(QRhi::DrawIndirect)
            && m_rhi->isFeatureSupported(QRhi::BaseInstanceIndirect);
    m_arenaIcbEnabled = m_arenaMdiEnabled && qgetenv("QSG_GPU_MDI_ICB") != "0";
    m_curveUnified = qgetenv("QSG_GPU_CURVE_UNIFIED") != "0";
    const QByteArray tiledEnv = qgetenv("QSG_GPU_TILED");
    m_tiledEnabled = !gles && (tiledEnv == "1" || tiledEnv == "2")
            && m_rhi->resourceLimit(QRhi::MaxFragmentStorageBuffers) >= 6
            && storageBufferBindings > tileEntryBufferBinding;
    m_tiledAllowTextureTargets = tiledEnv == "2";

    logFeatures();
}

void Renderer::logFeatures()
{
    if (m_shared->infoLogged || !QSG_LOG_INFO().isDebugEnabled())
        return;
    m_shared->infoLogged = true;

    qCDebug(QSG_LOG_INFO, "Using the experimental GPU-driven renderer (context %p)",
            static_cast<void *>(m_context));
    const auto feature = [](const char *name, bool enabled, const char *detail = nullptr) {
        if (detail)
            qCDebug(QSG_LOG_INFO, "  %s: %s (%s)", name, enabled ? "enabled" : "disabled", detail);
        else
            qCDebug(QSG_LOG_INFO, "  %s: %s", name, enabled ? "enabled" : "disabled");
    };
    const bool gles = usesGlesRecords(m_rhi);
    if (gles)
        feature("GLES vertex record textures", true, "storage-buffer vertex path unavailable");

    if (m_cullEnabled) {
        if (m_cullThreshold)
            qCDebug(QSG_LOG_INFO, "  GPU culling: enabled (minimum %u quad primitives)",
                    m_cullThreshold);
        else
            feature("GPU culling", true, "no scene size restriction");
    } else if (qgetenv("QSG_GPU_CULL") == "0") {
        feature("GPU culling", false, "QSG_GPU_CULL=0");
    } else if (gles) {
        feature("GPU culling", false, "requires storage-buffer vertex path");
    } else if (!m_rhi->isFeatureSupported(QRhi::DrawIndirect)) {
        feature("GPU culling", false, "QRhi::DrawIndirect unsupported");
    } else if (m_rhi->resourceLimit(QRhi::MaxStorageBufferBindings) <= cullChunkBufferBinding) {
        qCDebug(QSG_LOG_INFO, "  GPU culling: disabled (storage buffer binding %d unavailable)",
                cullChunkBufferBinding);
    } else {
        feature("GPU culling", false, "direct drawing preferred");
    }

    const char *arenaReason = !arenaRequested() ? "QSG_GPU_ARENA=0"
            : gles ? "requires storage-buffer vertex path"
            : !m_arenaSupported ? "QRhi::BaseInstance unsupported" : nullptr;
    feature("Arena geometry", m_arenaSupported, arenaReason);
    const bool arenaMdi = m_arenaSupported && m_arenaMdiEnabled;
    const char *arenaMdiReason = !m_arenaSupported ? arenaReason
            : qgetenv("QSG_GPU_MDI") == "0" ? "QSG_GPU_MDI=0"
            : !m_rhi->isFeatureSupported(QRhi::DrawIndirect) ? "QRhi::DrawIndirect unsupported"
            : !m_arenaMdiEnabled ? "QRhi::BaseInstanceIndirect unsupported" : nullptr;
    feature("Arena indirect draws", arenaMdi, arenaMdiReason);
    const bool nativeMdi = m_rhi->isFeatureSupported(QRhi::DrawIndirectMulti);
    feature("Native multi-draw", arenaMdi && nativeMdi,
            !arenaMdi ? "arena indirect draws disabled"
                    : !nativeMdi ? "QRhi::DrawIndirectMulti unsupported; QRhi fallback" : nullptr);
    feature("Arena indirect command buffers", m_arenaSupported && m_arenaIcbEnabled,
            !arenaMdi ? "arena indirect draws disabled"
                    : !m_arenaIcbEnabled ? "QSG_GPU_MDI_ICB=0" : nullptr);
    feature("Unified curve pipeline", m_arenaSupported && m_curveUnified,
            !m_arenaSupported ? "arena geometry disabled"
                    : !m_curveUnified ? "QSG_GPU_CURVE_UNIFIED=0" : nullptr);

    const bool analyticRects = analyticRectsEnabled();
    feature("Analytic rectangles", analyticRects,
            analyticRects ? nullptr : "QSG_GPU_ANALYTIC_RECTS=0");
    feature("Opaque promotion", analyticRects && opaquePromotionEnabled(),
            !analyticRects ? "analytic rectangles disabled"
                    : !opaquePromotionEnabled() ? "QSG_GPU_OPAQUE_PROMOTION=0" : nullptr);
    const bool layerAtlas = LayerAtlas::isEnabled();
    const bool msaa = m_context->msaaSampleCount() > 1;
    feature("Layer atlas", layerAtlas && !msaa,
            !layerAtlas ? "QSG_GPU_LAYER_ATLAS=0"
                    : msaa ? "MSAA enabled for render context" : "eligible layers only");
    feature("Bindless scene resources", m_shared->bindlessLayout, m_shared->bindlessDisabledReason);
    feature("Vertex clip rect clamp", m_vertexClipping);
    feature("Strict texturing", texSlotsPerSet == 1);
    const auto textAA = m_context->distanceFieldAntialiasing();
    const char *mode = textAA == QSGGlyphNode::HighQualitySubPixelAntialiasing
            ? "high quality subpixel" : textAA == QSGGlyphNode::LowQualitySubPixelAntialiasing
            ? "low quality subpixel" : "grayscale";
    qCDebug(QSG_LOG_INFO, "  Distance field text AA: %s", mode);
    if (m_tiledEnabled) {
        feature("Tiled rendering", true,
                m_tiledAllowTextureTargets ? "eligible windows and texture targets" : "eligible windows only");
    } else if (m_rhi->resourceLimit(QRhi::MaxFragmentStorageBuffers) < 6) {
        feature("Tiled rendering", false, "requires six fragment storage blocks");
    } else if (m_rhi->resourceLimit(QRhi::MaxStorageBufferBindings) <= tileEntryBufferBinding) {
        qCDebug(QSG_LOG_INFO, "  Tiled rendering: disabled (storage buffer binding %d unavailable)",
                tileEntryBufferBinding);
    } else {
        feature("Tiled rendering", false, "QSG_GPU_TILED is not 1 or 2");
    }
}

namespace {

class FallbackBatch final : public QSGBatchRenderer::Renderer
{
public:
    using QSGBatchRenderer::Renderer::Renderer;
    using QSGBatchRenderer::Renderer::releaseCachedResources;
    bool gpuReleaseDeferred = false;
#if defined(Q_OS_ANDROID)
    quint64 smallLayerGeneration = 0;
#endif

    void draw(const QSGRenderer &source)
    {
        setRenderTarget(source.renderTarget());
        setRootNode(source.rootNode());
        setDevicePixelRatio(source.devicePixelRatio());
        setDeviceRect(source.deviceRect());
        setViewportRect(source.viewportRect());
        setInvertFrontFace(source.invertFrontFace());
        setClearColor(source.clearColor());
        for (int i = 0; i < source.projectionMatrixCount(); ++i)
            setProjectionMatrix(source.projectionMatrix(i), i);
        for (int i = 0; i < source.projectionMatrixWithNativeNDCCount(); ++i)
            setProjectionMatrixWithNativeNDC(source.projectionMatrixWithNativeNDC(i), i);
        nodeUpdater()->updateStates(rootNode());
        render();
    }
};

static FallbackBatch *fallbackBatch(const QSGRenderer *owner)
{
    for (QObject *child : owner->children()) {
        if (auto *batch = dynamic_cast<FallbackBatch *>(child))
            return batch;
    }
    return nullptr;
}

}

Renderer::~Renderer()
{
    delete fallbackBatch(this);
    destroyGpuResources();
    releaseSharedState(m_context, m_shared);
    m_shared = nullptr;
}

static QSGGeometryNode *soleGeometryLeaf(QSGNode *node)
{
    QSGNode *child = node->firstChild();
    if (child && child == node->lastChild() && !child->firstChild()
            && child->type() == QSGNode::GeometryNodeType) {
        return static_cast<QSGGeometryNode *>(child);
    }
    return nullptr;
}

static bool isInternalRect(const QSGNode &node)
{
    return node.type() == QSGNode::GeometryNodeType
            && typeid(node) == typeid(QSGDefaultInternalRectangleNode);
}

static bool requiresMaterialShader(const QSGGeometryNode &node, [[maybe_unused]] bool nativeText)
{
    const auto *material = node.activeMaterial();
    if (!material)
        return false;
#if defined(Q_OS_ANDROID)
    if (nativeText && node.flags().testFlag(QSGNode::IsVisitableNode) && isDistanceFieldText(material))
        return true;
#endif
    if (typeid(*material) == typeid(QSGFlatColorMaterial)) {
        const auto &color = static_cast<const QSGFlatColorMaterial *>(material)->color();
        return color.spec() == QColor::ExtendedRgb || color.rgba64() != QRgba64::fromArgb32(color.rgba());
    }
    return typeid(*material) == typeid(QSGSmoothColorMaterial) && (!isInternalRect(node)
            || (node.geometry() && node.geometry()->vertexCount() > 4));
}

static void queueStructuralUpdate(std::vector<QSGNode *> &pending,
                                  QSet<QSGGeometryNode *> &dirtyGeometry, bool &structural)
{
    structural = true;
    for (auto *node : pending) {
        if (isInternalRect(*node))
            dirtyGeometry.insert(static_cast<QSGGeometryNode *>(node));
    }
    pending.clear();
}

void Renderer::maybePromoteToRoot(QSGNode *node)
{
    if (subtreeRenderableCount(node) < rootPromotionThreshold
            || m_promotedRoots.contains(node)) {
        return;
    }

    m_promotedRoots.insert(node);
    queueStructuralUpdate(m_dirtyStateRoots, m_dirtyPrimNodes, m_needsStructuralUpdate);
    qCDebug(lcGpuRenderer, "promoted transform node %p to a root", static_cast<void *>(node));
}

#if defined(Q_OS_ANDROID)
static bool isRectLayer(const QSGNode *node)
{
    for (auto *child = node->firstChild(); child; child = child->nextSibling()) {
        if (child->type() == QSGNode::GeometryNodeType) {
            if (!isInternalRect(*child))
                return false;
            const auto *rect = static_cast<const QSGGeometryNode *>(child);
            const auto *material = rect->activeMaterial();
            if (!rect->geometry() || rect->geometry()->vertexCount() != 4
                    || !material || typeid(*material) != typeid(QSGVertexColorMaterial))
                return false;
        } else if (child->type() != QSGNode::BasicNodeType && child->type() != QSGNode::TransformNodeType
                   && child->type() != QSGNode::OpacityNodeType) {
            return false;
        }
        if (child->firstChild() && !isRectLayer(child))
            return false;
    }
    return true;
}

static void prepareText(QSGNode *node)
{
    if (node->type() == QSGNode::GeometryNodeType && node->flags().testFlag(QSGNode::UsePreprocess)
            && typeid(*node) == typeid(QSGDistanceFieldGlyphNode)) {
        auto *glyph = static_cast<QSGGlyphNode *>(node);
        auto *parent = node->parent();
        if (parent && parent->type() == QSGNode::ClipNodeType)
            parent = parent->parent();
        auto *text = dynamic_cast<QSGInternalTextNode *>(parent);
        const auto *material = glyph->material();
        if (text && text->textStyle() == QSGTextNode::Normal && !glyph->geometry()->vertexCount()
                && (!material || typeid(*material) == typeid(QSGDistanceFieldTextMaterial))
                && qEnvironmentVariableIsEmpty("QSG_DISTANCEFIELD_ANTIALIASING")) {
            glyph->setPreferredAntialiasingMode(QSGGlyphNode::HighQualitySubPixelAntialiasing);
            glyph->update();
        }
    }
    for (auto *child = node->firstChild(); child; child = child->nextSibling())
        prepareText(child);
}
#endif

void Renderer::nodeChanged(QSGNode *node, QSGNode::DirtyState state)
{
    QSGRenderer::nodeChanged(node, state);

    if ((state & QSGNode::DirtyForceUpdate) && node != rootNode()
            && node->type() == QSGNode::RootNodeType) {
        state.setFlag(QSGNode::DirtyForceUpdate, false);
        if (!state)
            return;
    }

    if (state & (QSGNode::DirtyNodeAdded | QSGNode::DirtyNodeRemoved | QSGNode::DirtySubtreeBlocked
                 | QSGNode::DirtyGeometry | QSGNode::DirtyMaterial | QSGNode::DirtyForceUpdate)) {
        ++m_contentGeneration;
    }
#if defined(Q_OS_ANDROID)
    if ((state & QSGNode::DirtyNodeAdded) && !m_subpixelTextSupported && m_rhi->backend() == QRhi::Vulkan)
        prepareText(node);
#endif

    if (m_needsFullRebuild && fallbackBatch(this)) [[unlikely]]
        return;

    if (state == QSGNode::DirtyForceUpdate && node->type() == QSGNode::TransformNodeType
            && !m_dirtyStateRoots.empty() && m_dirtyStateRoots.back() == node) {
        if (auto *leaf = soleGeometryLeaf(node); leaf && m_dirtyPrimNodes.contains(leaf)) {
            const auto it = m_nodeToPrim.constFind(leaf);
            if (it != m_nodeToPrim.cend() && m_primTex[it->firstPrim].glyphCache)
                return;
        }
    }

    if (state & QSGNode::DirtyForceUpdate) {
        m_needsFullRebuild = true;
        clearAll(m_dirtyStateRoots, m_dirtyPrimNodes);
        return;
    }

    if (state & (QSGNode::DirtyNodeAdded | QSGNode::DirtyNodeRemoved
                 | QSGNode::DirtySubtreeBlocked)) {
        queueStructuralUpdate(m_dirtyStateRoots, m_dirtyPrimNodes, m_needsStructuralUpdate);
        if (state & QSGNode::DirtyNodeRemoved)
            nodeWasRemoved(node);
        return;
    }

    if (m_needsFullRebuild)
        return;
    if ((state & QSGNode::DirtyMatrix) && node->type() == QSGNode::TransformNodeType)
        maybePromoteToRoot(node);

    if ((state & (QSGNode::DirtyMatrix | QSGNode::DirtyOpacity)) && !m_needsStructuralUpdate) {
        if (isInternalRect(*node))
            queueStructuralUpdate(m_dirtyStateRoots, m_dirtyPrimNodes, m_needsStructuralUpdate);
        else if (m_dirtyStateRoots.empty() || m_dirtyStateRoots.back() != node)
            m_dirtyStateRoots.push_back(node);
    }

    if (state & (QSGNode::DirtyGeometry | QSGNode::DirtyMaterial)) {
        if (node->type() == QSGNode::GeometryNodeType) {
            if (!m_needsStructuralUpdate && isInternalRect(*node)) {
                if (!m_dirtyStateRoots.empty() && m_dirtyStateRoots.back() == node)
                    return;
                if (m_dirtyStateRoots.size() < size_t(m_nodeToPrim.size())) {
                    m_dirtyStateRoots.push_back(node);
                    return;
                }
            }
            m_dirtyPrimNodes.insert(static_cast<QSGGeometryNode *>(node));
        } else if (node->type() == QSGNode::RenderNodeType) {
            if (const auto it = m_nodeToSlow.constFind(node); it != m_nodeToSlow.cend())
                m_slowElems[it.value()].needsPrepare = true;
        } else if (node->type() == QSGNode::ClipNodeType && state == QSGNode::DirtyGeometry
                   && !m_needsStructuralUpdate) {
            m_dirtyStateRoots.push_back(node);
        } else {
            queueStructuralUpdate(m_dirtyStateRoots, m_dirtyPrimNodes, m_needsStructuralUpdate);
        }
    }
}

void Renderer::nodeWasRemoved(QSGNode *node)
{
    switch (node->type()) {
    case QSGNode::GeometryNodeType: {
        QSGGeometryNode *gn = static_cast<QSGGeometryNode *>(node);
        if (const auto it = m_nodeToPrim.constFind(gn); it != m_nodeToPrim.cend()) {
            freeSpan(it.value());
            m_nodeToPrim.erase(it);
        }
        m_dirtyPrimNodes.remove(gn);
        m_slackNodes.remove(gn);
        m_opacityCulledNodes.remove(gn);
        break;
    }
    case QSGNode::TransformNodeType: {
        m_promotedRoots.remove(node);
        if (const auto it = m_nodeToRootSlot.constFind(node); it != m_nodeToRootSlot.cend()) {
            m_roots[it.value()].node = nullptr;
            m_nodeToRootSlot.erase(it);
        }
        break;
    }
    default:
        break;
    }
    for (QSGNode *child = node->firstChild(); child; child = child->nextSibling())
        nodeWasRemoved(child);
}

void Renderer::releaseCachedResources()
{
    if (auto *batch = fallbackBatch(this)) {
        batch->releaseCachedResources();
        if (std::exchange(batch->gpuReleaseDeferred, false)) {
            destroyGpuResources();
            m_slowElems.clear();
        }
    } else {
        destroyGpuResources();
    }
    m_needsFullRebuild = true;
}

void Renderer::destroyGpuResources()
{
    if (m_shared->cullTableOwner == this)
        m_shared->cullTableOwner = nullptr;
    m_opaquePipeline = m_alphaPipeline = nullptr;
    for (TextureSet &set : m_textureSets)
        releaseTextureSet(set);
    m_textureSets.clear();
    m_srb = nullptr;
    glesRecords.erase(this);
    deferredQuadPipelines.erase(this);
    m_textureSetSrbsDirty = true;
    deleteAndNull(m_primBuf, m_stateBuf, m_orderBuf, m_gradientBuf, m_clipBuf, m_rootBuf,
                  m_viewUbuf);
    m_viewDataCacheValid = false;
    deleteAllAndClear(m_arenaSpanIcbs);
    deleteAndNull(m_tilePipeline, m_tileSrb);
    m_tileSrbDirty = false;
    deleteAndNull(m_tileUbuf, m_tileHeaderBuf, m_tileEntryBuf, m_tileInvBuf);
    m_tiledThisFrame = false;
    deleteAndNull(m_cullFlagsSrb, m_cullScanSrb, m_cullScatterSrb, m_culledOrderBuf,
                  m_indirectBuf, m_cullRunBuf, m_cullUbuf, m_cullScratchBuf, m_cullChunkBuf,
                  m_arenaVbuf, m_arenaInstanceBuf, m_arenaIndirectBuf, m_arenaIbuf,
                  m_slowVbuf, m_slowIbuf, m_slowUbuf);
    for (SlowElement &e : m_slowElems) {
        deleteAndNull(e.srb);
        e.pipeline = nullptr;
        e.needsPrepare = true;
    }
    deleteAllAndClear(m_slowPipelines, m_stencilPipelines);
    m_stencilChains.clear();
    deleteAndNull(m_stencilSrb, m_stencilVbuf, m_stencilIbuf, m_stencilUbuf);
    m_stencilSrbDirty = false;
    deleteAllAndClear(m_slowShaders, m_slowSamplers);
    memset(m_arenaPipelines, 0, sizeof(m_arenaPipelines));
    m_pipelineRpDesc = nullptr;
    m_pipelineSampleCount = 0;
    m_fullUploadPending = true;
}

static bool mapsAabbToAabb(const float *m)
{
    const bool diagonal = m[4] == 0.0f && m[1] == 0.0f;
    const bool antiDiagonal = m[0] == 0.0f && m[5] == 0.0f;
    return (diagonal || antiDiagonal)
            && m[3] == 0.0f && m[7] == 0.0f && m[11] == 0.0f && m[15] == 1.0f;
}

static bool mapsAabbToAabb(const QMatrix4x4 &m)
{
    return mapsAabbToAabb(m.constData());
}

#if defined(Q_OS_ANDROID)
static bool canTrimBlocks(const float *view, const QRect &viewport, const QRect &device)
{
    return viewport == device && viewport.topLeft().isNull()
            && !view[1] && !view[4] && !view[8] && !view[9] && mapsAabbToAabb(view);
}
#endif

#if defined(Q_OS_WIN)
static bool nearestSampleIsStable(float origin, float pixels, int texels)
{
    if (origin != std::trunc(origin) || !(pixels >= 1 && pixels <= 65536) || pixels != std::trunc(pixels))
        return false;
    const int divisor = std::gcd(int(pixels), texels);
    return int(pixels) / divisor <= 8 && (texels / divisor) % 2 != 0;
}

static bool samplesNearest(const QRhiSampler *sampler)
{
    return sampler && (sampler->minFilter() == QRhiSampler::Nearest || sampler->magFilter() == QRhiSampler::Nearest);
}

static bool pixelTranslation(const float *m)
{
    return mapsAabbToAabb(m) && m[0] == 1 && m[5] == 1 && !m[2] && !m[6] && !m[8] && !m[9]
            && std::trunc(m[12]) == m[12] && std::trunc(m[13]) == m[13];
}
#endif

static bool clipMappingChanged(const float *before, const QMatrix4x4 &after)
{
#if defined(Q_OS_WIN)
    if (pixelTranslation(before) != pixelTranslation(after.constData()))
        return true;
#endif
    return mapsAabbToAabb(before) != mapsAabbToAabb(after);
}

static constexpr quint32 gradientRef(const PrimRecord &prim)
{
    return std::bit_cast<quint32>(prim.extra[3]);
}

#if defined(Q_OS_ANDROID)
static int interiorAxis(const PrimRecord &shape, const PrimRecord &core, const NodeStateRecord &state,
                        const QMatrix4x4 &root, float inset)
{
    const auto unscaled = [](const float *m) {
        return m[0] == 1 && m[5] == 1 && mapsAabbToAabb(m)
                && m[2] == 0 && m[6] == 0 && m[8] == 0 && m[9] == 0 && m[14] == 0;
    };
    if (state.opacity != 1 || !unscaled(state.xform) || !unscaled(root.constData())
            || shape.stateIndex != core.stateIndex || shape.color != core.color
            || (shape.kindTex & 255u) != quint32(MaterialKind::RoundedRect)
            || (core.kindTex & 255u) != quint32(MaterialKind::FlatColor)
            || gradientRef(shape) != 0 || (shape.color >> 24) != 255)
        return -1;
    const int axis = shape.rect[2] >= shape.rect[3] ? 1 : 0;
    const int other = 1 - axis;
    const float radius = std::ranges::max(shape.uvRect);
    if (radius < 2 || !(inset >= 0.75f && inset <= radius)
            || core.rect[other] - shape.rect[other] < radius
            || shape.rect[other] + shape.rect[other + 2] - core.rect[other] - core.rect[other + 2] < radius
            || shape.rect[axis + 2] <= core.rect[axis + 2] + 2 * inset)
        return -1;
    return axis;
}
#endif

static constexpr quint32 arenaIndexBytes(QRhiCommandBuffer::IndexFormat format)
{
    return format == QRhiCommandBuffer::IndexUInt32 ? 4 : 2;
}

static size_t alignBufferData(std::vector<quint8> &data, quint32 alignment)
{
    if (const auto rem = data.size() % alignment)
        data.resize(data.size() + alignment - rem);
    return data.size();
}

static void patchBytes(std::vector<quint8> &data, DirtyRange &dirty, size_t offset,
                       const void *src, size_t size)
{
    if (!size || !memcmp(data.data() + offset, src, size))
        return;
    memcpy(data.data() + offset, src, size);
    dirty.add(quint32(offset), quint32(offset + size - 1));
}

template<std::unsigned_integral Index>
static void copyIndices16(quint8 *dst, const Index *src, quint32 count)
{
    for (quint32 i = 0; i < count; ++i) {
        const quint16 index = quint16(src[i]);
        memcpy(dst + size_t(i) * sizeof(index), &index, sizeof(index));
    }
}

enum class ArenaWrite { Append, Update };

template<ArenaWrite Mode>
static void writeArena(const BuiltPrim &bp, auto &ref, std::vector<quint8> &vertices,
                       std::vector<quint8> &indices, DirtyRange &dirtyVerts, DirtyRange &dirtyIndices)
{
    constexpr bool Append = Mode == ArenaWrite::Append;
    const auto write = [](std::vector<quint8> &data, DirtyRange &dirty, auto &first, const void *src,
                          quint32 count, quint32 stride, quint32 alignment, bool narrow = false) {
        if constexpr (Append)
            first = quint32(alignBufferData(data, alignment) / stride);
        if (!count)
            return;
        const size_t offset = size_t(first) * stride;
        const size_t size = size_t(count) * stride;
        if (narrow) {
            Q_ASSERT(stride == sizeof(quint16));
            if constexpr (Append)
                data.resize(offset + size);
            copyIndices16(data.data() + offset, static_cast<const quint32 *>(src), count);
        } else if constexpr (Append) {
            const auto *bytes = static_cast<const quint8 *>(src);
            data.insert(data.end(), bytes, bytes + size);
        } else {
            return patchBytes(data, dirty, offset, src, size);
        }
        dirty.add(quint32(offset), quint32(offset + size - 1));
    };
    const quint32 stride = arenaStrideFor(bp.arenaFamily);
    write(vertices, dirtyVerts, ref.firstVertex, bp.arenaVertexData, bp.arenaVertexCount, stride, stride);
    if (bp.arenaIndexCount)
        write(indices, dirtyIndices, ref.firstIndex, bp.arenaIndexData, bp.arenaIndexCount,
              arenaIndexBytes(arenaIndexFormatFor(bp.arenaFamily)), 4, bp.arenaIndexNarrowing);
}

static quint32 appendBytes(std::vector<quint8> &data, const void *src, quint32 bytes, quint32 alignment)
{
    const auto offset = quint32(alignBufferData(data, alignment));
    const auto *begin = static_cast<const quint8 *>(src);
    data.insert(data.end(), begin, begin + bytes);
    return offset;
}

static bool writeSlowIndices(const QSGGeometry &g, const QRhi *rhi, auto &draw,
                             std::vector<quint8> &data, quint32 &offset,
                             DirtyRange *dirty = nullptr, quint32 capacity = 0)
{
    using Triangle = quint32[3];
    const bool fan = g.drawingMode() == QSGGeometry::DrawTriangleFan
            && !rhi->isFeatureSupported(QRhi::TriangleFanTopology);
    const int count = g.indexCount() ? g.indexCount() : g.vertexCount();
    if (fan && (count < 3 || quint32(count - 2) > std::numeric_limits<quint32>::max() / sizeof(Triangle))) {
        draw.vertexCount = draw.indexCount = 0;
        return true;
    }
    draw.indexCount = fan ? 3u * quint32(count - 2) : quint32(g.indexCount());
    if (!draw.indexCount)
        return true;
    draw.indexFormat = fan || g.indexType() == QSGGeometry::UnsignedIntType
            ? QRhiCommandBuffer::IndexUInt32 : QRhiCommandBuffer::IndexUInt16;
    const quint32 bytes = draw.indexCount * arenaIndexBytes(draw.indexFormat);
    if (dirty && bytes > capacity)
        return false;
    if (!fan && g.indexType() != QSGGeometry::UnsignedByteType) {
        if (dirty)
            patchBytes(data, *dirty, offset, g.indexData(), bytes);
        else
            offset = appendBytes(data, g.indexData(), bytes, 4);
        return true;
    }
    if (dirty) {
        dirty->add(offset, offset + bytes - 1);
    } else {
        offset = quint32(alignBufferData(data, 4));
        data.resize(data.size() + bytes);
    }
    auto *dst = data.data() + offset;
    if (fan) {
        const auto expand = [&](auto indices) {
            const quint32 center = indices[0];
            for (int i = 2; i < count; ++i) {
                const Triangle triangle{center, indices[i - 1], indices[i]};
                memcpy(dst, triangle, sizeof(triangle));
                dst += sizeof(triangle);
            }
        };
        if (!g.indexCount())
            expand(std::views::iota(0u));
        else if (g.indexType() == QSGGeometry::UnsignedIntType)
            expand(g.indexDataAsUInt());
        else if (g.indexType() == QSGGeometry::UnsignedShortType)
            expand(g.indexDataAsUShort());
        else
            expand(static_cast<const quint8 *>(g.indexData()));
    } else {
        copyIndices16(dst, static_cast<const quint8 *>(g.indexData()), draw.indexCount);
    }
    return true;
}

static std::pair<quint32, quint32> appendSlowGeometry(const QSGGeometry &g, const QRhi *rhi, auto &draw,
                                                      std::vector<quint8> &vertices,
                                                      std::vector<quint8> &indices)
{
    draw.vertexCount = quint32(g.vertexCount());
    const auto vb = appendBytes(vertices, g.vertexData(), draw.vertexCount * quint32(g.sizeOfVertex()), 4);
    quint32 ib = 0;
    writeSlowIndices(g, rhi, draw, indices, ib);
    return {vb, ib};
}

static bool sameScale(const QMatrix4x4 &a, const QMatrix4x4 &b)
{
    const float da = float(qAbs(a.determinant()));
    const float db = float(qAbs(b.determinant()));
    return da == db || qFuzzyCompare(da, db);
}

static QMatrix4x4 xformMatrix(const float *xform)
{
    QMatrix4x4 m;
    memcpy(m.data(), xform, 16 * sizeof(float));
    return m;
}

static const QColor *flatColor(const QSGGeometryNode *node, quint32 kind)
{
    if ((kind & (BaseOpaqueBit | 0xffu)) != quint32(MaterialKind::FlatColor))
        return nullptr;
    const auto *material = node->activeMaterial();
    if (!material || typeid(*material) != typeid(QSGFlatColorMaterial))
        return nullptr;
    return &static_cast<const QSGFlatColorMaterial *>(material)->color();
}

static float quadOpacity(const QSGGeometryNode *node, quint32 kind, float inherited)
{
    const auto *color = flatColor(node, kind);
    return color ? inherited * color->alphaF() : inherited;
}

static float applyFlatColor(const QSGGeometryNode *node, std::span<BuiltPrim> built, float inherited)
{
    if (built.size() == 1 && !built.front().baseOpaque
            && built.front().arenaTopology == ArenaTopology::None) {
        auto &prim = built.front().prim;
        if (const auto *color = flatColor(node, prim.kindTex)) {
            prim.color = qRgb(color->blue(), color->green(), color->red());
            return inherited * color->alphaF();
        }
    }
    return inherited;
}

static NodeStateRecord makeStateRecord(const QMatrix4x4 &local, float opacity,
                                       quint32 clipIndex, quint32 rootIndex)
{
    NodeStateRecord state;
    memcpy(state.xform, local.constData(), 16 * sizeof(float));
    state.opacity = opacity;
    state.clipIndex = clipIndex;
    state.rootIndex = rootIndex;
    state.flags = 0;
    return state;
}

static bool stateChangeAffectsScale(quint32 kind, const float *oldXform,
                                    const QMatrix4x4 &newLocal)
{
    if (!isScaleDependentKind(kind))
        return false;
    return !sameScale(xformMatrix(oldXform), newLocal);
}

static bool ensureBufferCapacity(QRhi *rhi, QRhiBuffer *&buf, QRhiBuffer::Type type,
                                 QRhiBuffer::UsageFlags usage, quint64 neededSize, bool &changed)
{
    const quint32 currentSize = buf ? buf->size() : 0;
    if (currentSize && currentSize >= neededSize)
        return true;

    const quint64 mask = usage.testFlag(QRhiBuffer::StorageBuffer) ? 3 : 0;
    const quint64 limit = std::numeric_limits<quint32>::max() - mask;
    if (neededSize > limit) [[unlikely]] {
        qCWarning(lcGpuRenderer, "GPU renderer buffer size exceeds QRhi limits");
        return false;
    }
    quint64 capacity = qMax(currentSize, 256u);
    while (capacity < neededSize)
        capacity += capacity / 2 + 64;
    const auto size = quint32(((capacity > limit ? neededSize : capacity) + mask) & ~mask);
    if (!buf)
        buf = rhi->newBuffer(type, usage, size);
    else
        buf->setSize(size);
    if (!buf->create()) {
        buf->setSize(0);
        qCWarning(lcGpuRenderer, "Failed to create GPU renderer buffer of %u bytes", size);
        return false;
    }
    changed = true;
    return true;
}

struct SlowAttribute {
    QRhiVertexInputAttribute::Format format;
    quint32 size;
};

static constexpr std::optional<SlowAttribute> slowAttribute(const QSGGeometry::Attribute &a)
{
    using enum QRhiVertexInputAttribute::Format;
    constexpr std::array floats{Float, Float2, Float3, Float4};
    const quint32 n = quint32(a.tupleSize);
    if (n == 0 || n > floats.size())
        return std::nullopt;
    if (a.type == QSGGeometry::FloatType)
        return SlowAttribute{floats[n - 1], n * quint32(sizeof(float))};
    if (a.type == QSGGeometry::UnsignedByteType && n != 3)
        return SlowAttribute{n == 4 ? UNormByte4 : n == 2 ? UNormByte2 : UNormByte, n};
    return std::nullopt;
}

static constexpr std::optional<QRhiGraphicsPipeline::Topology> slowTopology(unsigned mode, const QRhi *rhi)
{
    using enum QRhiGraphicsPipeline::Topology;
    switch (mode) {
    case QSGGeometry::DrawPoints: return Points;
    case QSGGeometry::DrawLines: return Lines;
    case QSGGeometry::DrawLineStrip: return LineStrip;
    case QSGGeometry::DrawTriangles: return Triangles;
    case QSGGeometry::DrawTriangleStrip: return TriangleStrip;
    case QSGGeometry::DrawTriangleFan:
        return rhi->isFeatureSupported(QRhi::TriangleFanTopology) ? TriangleFan : Triangles;
    }
    return std::nullopt;
}

class RenderNodeState : public QSGRenderNode::RenderState
{
public:
    const QMatrix4x4 *projectionMatrix() const override { return m_projectionMatrix; }
    QRect scissorRect() const override { return m_scissorRect.value_or(QRect()); }
    bool scissorEnabled() const override { return m_scissorRect.has_value(); }
    int stencilValue() const override { return m_stencilValue; }
    bool stencilEnabled() const override { return m_stencilValue != 0; }
    const QRegion *clipRegion() const override { return nullptr; }

    const QMatrix4x4 *m_projectionMatrix = nullptr;
    std::optional<QRect> m_scissorRect;
    int m_stencilValue = 0;
};

QSGMaterialShader *Renderer::slowShaderFor(QSGMaterial *material)
{
    if (!material)
        return nullptr;
    QSGMaterialType *type = material->type();
    if (auto it = m_slowShaders.constFind(type); it != m_slowShaders.cend())
        return it.value();

    QSGMaterialShader *shader = material->createShader(QSGRendererInterface::RenderMode2D);
    if (shader)
        m_context->initializeRhiShader(shader, QShader::StandardShader);
    m_slowShaders.insert(type, shader);
    return shader;
}

static bool staticColorMaterial(const QSGMaterial &material)
{
    return typeid(material) == typeid(QSGVertexColorMaterial) || typeid(material) == typeid(QSGFlatColorMaterial);
}

static bool inheritsClipDepth(const QSGGeometryNode *node, bool fixed = false);

static quint32 clipDepthFlags(const QSGMaterial *material)
{
    return material->flags().toInt() & QSGMaterial::NoBatching;
}

static bool sameColorGroup(const QSGGeometryNode *a, const QSGGeometryNode *b)
{
    if (!a || b->parent() != a->parent() || a->opaqueMaterial() || b->opaqueMaterial())
        return false;
    const auto *x = a->activeMaterial();
    const auto *y = b->activeMaterial();
    const auto *g = a->geometry();
    const auto *h = b->geometry();
    return x && y && g && h && staticColorMaterial(*x) && typeid(*x) == typeid(*y)
            && ((x->flags() ^ y->flags()) & ~QSGMaterial::NoBatching) == 0
            && g->drawingMode() == h->drawingMode() && g->indexType() == h->indexType()
            && g->attributes() == h->attributes() && g->attributeCount() == h->attributeCount()
            && g->sizeOfVertex() == h->sizeOfVertex() && x->compare(y) == 0;
}

static bool appendColorGeometry(auto &draw, QSGGeometryNode *node, std::vector<quint8> &vertices)
{
    const auto *g = node->geometry();
    const auto mode = g->drawingMode();
    const bool strip = mode == QSGGeometry::DrawTriangleStrip;
    if (g->indexCount() || draw.indexCount
            || g->vertexCount() < 3 || draw.vertexCount < 3
            || (!strip && (mode != QSGGeometry::DrawTriangles || g->vertexCount() % 3 || draw.vertexCount % 3))
            || clipDepthFlags(node->activeMaterial()) || clipDepthFlags(draw.node->activeMaterial())
            || !inheritsClipDepth(node, true))
        return false;

    const size_t stride = g->sizeOfVertex();
    const auto *src = static_cast<const quint8 *>(g->vertexData());
    const quint32 bridge = strip ? 2 : 0;
    const size_t start = vertices.size();
    const quint64 end = start + stride * (quint64(bridge) + g->vertexCount());
    if (!stride || draw.vbOffset + quint64(draw.vertexCount) * stride != start
            || end > std::min<size_t>(vertices.max_size(), std::numeric_limits<quint32>::max()))
        return false;
    vertices.resize(size_t(end));
    auto *dst = vertices.data() + start;
    if (bridge) {
        memcpy(dst, dst - stride, stride);
        memcpy(dst + stride, src, stride);
    }
    memcpy(dst + bridge * stride, src, g->vertexCount() * stride);
    draw.vertexCount += bridge + g->vertexCount();
    draw.vbCapacity = 0;
    return true;
}

bool Renderer::addSlowElement(QSGGeometryNode *gn, QSGRenderNode *rn, const BuildContext &ctx)
{
    SlowElement e;
    e.node = gn;
    e.renderNode = rn;
    quint32 depthFlags = 0;

    if (gn) {
        const QSGGeometry *g = gn->geometry();
        if (!slowTopology(g->drawingMode(), m_rhi))
            return false;
        for (const auto &attr : std::span(g->attributes(), size_t(g->attributeCount()))) {
            if (!slowAttribute(attr))
                return false;
        }
        auto *material = gn->activeMaterial();
        if (!material)
            return false;
        depthFlags = clipDepthFlags(material);
        if (ctx.clipIndex != ClipNone && !m_slowElems.empty()) {
            auto &last = m_slowElems.back();
            if (last.primIndex == m_paintOrder.back() && sameColorGroup(last.node, gn)) {
                depthFlags = m_states[last.stateIndex].flags;
                if (!depthFlags && !m_dirtyPrimNodes.contains(gn) && !m_dirtyPrimNodes.contains(last.node)
                        && appendColorGeometry(last, gn, m_slowVertexData)) {
                    m_paintOrder.push_back(last.primIndex);
                    return true;
                }
            }
        }
        e.shader = slowShaderFor(material);
        if (!e.shader)
            return false;

        e.ubufSize = quint32(QSGMaterialShaderPrivate::get(e.shader)->masterUniformData.size());
        const quint32 align = m_rhi->ubufAlignment();
        e.ubufOffset = m_slowUbufBytes;
        m_slowUbufBytes += ((e.ubufSize + align - 1) / align) * align;

        std::tie(e.vbOffset, e.ibOffset) = appendSlowGeometry(*g, m_rhi, e, m_slowVertexData, m_slowIndexData);
        e.vbCapacity = e.vertexCount * quint32(g->sizeOfVertex());
        e.ibCapacity = e.indexCount * arenaIndexBytes(e.indexFormat);
    }

    e.stateIndex = quint32(m_states.size());
    m_states.push_back(makeStateRecord(ctx.local, ctx.opacity, ctx.clipIndex, ctx.rootSlot));
    m_states.back().flags = depthFlags;

    e.primIndex = quint32(m_prims.size());
    const quint32 slowIndex = quint32(m_slowElems.size());

    auto &prim = m_prims.emplace_back();
    prim.stateIndex = e.stateIndex;
    prim.kindTex = quint32(MaterialKind::Slow);
    m_primTex.emplace_back();
    m_primIsOpaque.push_back(0);
    m_primIsCore.push_back(0);
    m_arenaRefs.emplace_back();
    m_primSlow.push_back(slowIndex);

    m_slowElems.push_back(e);
    m_paintOrder.push_back(e.primIndex);
    if (gn)
        m_nodeToPrim.insert(gn, PrimSpan{e.primIndex, 1, e.stateIndex});
    else
        m_nodeToSlow.insert(rn, slowIndex);
    return true;
}

void Renderer::markAllSlowElementsDirty()
{
    for (SlowElement &e : m_slowElems)
        e.needsPrepare = true;
}

static std::optional<QRect> intersectScissors(quint32 index, std::span<const ClipRecord> clips,
                                              std::span<const ResolvedClip> resolved,
                                              std::span<const QRect> rects, std::optional<QRect> area = {})
{
    for (quint32 i = index; i < rects.size(); i = clips[i].parentIndex) {
        if (clips[i].rectangular && resolved[i].kind == 0)
            area = area ? *area & rects[i] : rects[i];
    }
    return area;
}

static QRect deviceViewport(const QSGRenderer &renderer)
{
    const QRect vr = renderer.viewportRect();
    return {vr.x(), renderer.deviceRect().bottom() - vr.bottom(), vr.width(), vr.height()};
}

static bool isEmptyScissor(const QRhiScissor &scissor)
{
    const auto rect = scissor.scissor();
    return rect[2] <= 0 || rect[3] <= 0;
}

QRhiScissor Renderer::scissorForClip(quint32 clipIndex) const
{
    const QRect r = *intersectScissors(clipIndex, m_clips, m_resolvedClips,
                                       m_resolvedClipDeviceRects, deviceViewport(*this));
    return QRhiScissor(r.x(), r.y(), r.width(), r.height());
}

void Renderer::prepareRenderNode(SlowElement &e)
{
    QSGRenderNodePrivate *rd = QSGRenderNodePrivate::get(e.renderNode);
    const NodeStateRecord &state = m_states[e.stateIndex];
    if (e.stencil && !m_stencilChains.contains(state.clipIndex))
        return;

    rd->m_localMatrix = m_roots[state.rootIndex].abs * xformMatrix(state.xform);
    rd->m_matrix = &rd->m_localMatrix;
    rd->m_opacity = state.opacity;

    rd->m_clip_list = state.clipIndex == ClipNone ? nullptr : m_clips[state.clipIndex].node;

    rd->m_rt = renderTarget();
    rd->m_projectionMatrix.resize(1);
    rd->m_projectionMatrix[0] = projectionMatrix(0);
    rd->m_projectionMatrix[0](2, 2) = m_zRangeValue;
    rd->m_projectionMatrix[0](2, 3) = m_prims[e.primIndex].z;

    e.renderNode->prepare();
    e.needsPrepare = false;
}

static constexpr bool needsBlendConstant(QRhiGraphicsPipeline::BlendFactor factor)
{
    using enum QRhiGraphicsPipeline::BlendFactor;
    return factor == ConstantColor || factor == OneMinusConstantColor
            || factor == ConstantAlpha || factor == OneMinusConstantAlpha;
}

static constexpr const char *samplerTypeName(QShaderDescription::VariableType type)
{
    using enum QShaderDescription::VariableType;
    constexpr std::array names{
        "sampler1D", "sampler2D", "sampler2DMS", "sampler3D", "samplerCube", "sampler1DArray",
        "sampler2DArray", "sampler2DMSArray", "sampler3DArray", "samplerCubeArray", "sampler2DRect",
        "samplerBuffer", "samplerExternalOES"
    };
    static_assert(SamplerExternalOES - Sampler1D + 1 == names.size());
    return type >= Sampler1D && type <= SamplerExternalOES ? names[type - Sampler1D] : "sampler";
}

static QRhiSampler *cachedSampler(QRhi *rhi, auto &cache, const auto &key, const QSGSamplerDescription &desc)
{
    const auto [it, inserted] = cache.tryEmplace(key, nullptr);
    if (!inserted)
        return it.value();

    constexpr auto filter = [](QSGTexture::Filtering f) {
        return f == QSGTexture::Linear ? QRhiSampler::Linear : QRhiSampler::Nearest;
    };
    constexpr auto wrap = [](QSGTexture::WrapMode mode) {
        switch (mode) {
        case QSGTexture::Repeat: return QRhiSampler::Repeat;
        case QSGTexture::MirroredRepeat: return QRhiSampler::Mirror;
        default: return QRhiSampler::ClampToEdge;
        }
    };
    const auto mip = desc.mipmapFiltering == QSGTexture::None ? QRhiSampler::None : filter(desc.mipmapFiltering);
    auto sampler = std::unique_ptr<QRhiSampler>(rhi->newSampler(filter(desc.filtering), filter(desc.filtering),
            mip, wrap(desc.horizontalWrap), wrap(desc.verticalWrap)));
    if (!sampler || !sampler->create()) {
        cache.erase(it);
        return nullptr;
    }
    it.value() = sampler.release();
    return it.value();
}

static QRhiSampler *fallbackSampler(SharedState *shared)
{
    return shared->samplers.isEmpty() ? cachedSampler(shared->rhi, shared->samplers, 0u, {})
                                      : shared->samplers.constBegin().value();
}

static bool inheritsClipDepth(const QSGGeometryNode *node, bool fixed)
{
    const auto flags = node->activeMaterial()->flags();
    const auto *g = node->geometry();
    if (flags.testFlag(QSGMaterial::RequiresFullMatrix)
            || g->indexType() != QSGGeometry::UnsignedShortType)
        return false;
    constexpr std::array modes{QSGGeometry::DrawTriangles, QSGGeometry::DrawTriangleStrip,
                               QSGGeometry::DrawLines, QSGGeometry::DrawPoints};
    if (!std::ranges::contains(modes, g->drawingMode()))
        return false;
    const auto limit = flags.testFlag(QSGMaterial::RequiresDeterminant)
            ? QMatrix4x4::Scale : QMatrix4x4::Rotation;
    for (const auto *p = node->parent(); p; p = p->parent()) {
        if (p->type() == QSGNode::ClipNodeType)
            return std::ranges::any_of(std::span(g->attributes(), g->attributeCount()), [](const auto &a) {
                return a.isVertexCoordinate && a.type == QSGGeometry::FloatType && a.tupleSize == 2;
            });
        if (p->type() == QSGNode::TransformNodeType
                && (fixed || static_cast<const QSGTransformNode *>(p)->matrix().flags() >= limit))
            return false;
    }
    return false;
}

static void setStencilOps(QRhiGraphicsPipeline *ps, const QRhiGraphicsPipeline::StencilOpState &op)
{
    ps->setStencilTest(true);
    ps->setStencilFront(op);
    ps->setStencilBack(op);
}

static bool createSrb(QRhiShaderResourceBindings *&srb, const char *description)
{
    if (srb->create())
        return true;
    qCWarning(lcGpuRenderer, "Failed to create %s", description);
    deleteAndNull(srb);
    return false;
}

void Renderer::prepareSlowElement(SlowElement &e, QRhiResourceUpdateBatch *rub)
{
    if (e.renderNode)
        return prepareRenderNode(e);
    if (!e.vertexCount)
        return;

    const NodeStateRecord &nsr = m_states[e.stateIndex];
    if (nsr.clipIndex != ClipNone && !e.stencil && isInternalRect(*e.node)
            && isEmptyScissor(scissorForClip(nsr.clipIndex)))
        return;
    QSGMaterial *material = e.node->activeMaterial();
    if (!e.needsPrepare && staticColorMaterial(*material))
        return;
    QSGMaterialShader *shader = e.shader;
    const bool dynamicPipeline = shader->flags().testFlag(QSGMaterialShader::UpdatesGraphicsPipelineState);
    const bool reusePipeline = !e.needsPrepare && e.pipeline && !dynamicPipeline;
    QSGMaterialShaderPrivate *sd = QSGMaterialShaderPrivate::get(shader);

    m_current_model_view_matrix = m_roots[nsr.rootIndex].abs * xformMatrix(nsr.xform);
    m_current_determinant = m_current_model_view_matrix.determinant();
    m_current_opacity = nsr.opacity;
    m_current_projection_matrix[0] = projectionMatrix(0);
    const auto &model = m_current_model_view_matrix;
    const bool planar = nsr.clipIndex != ClipNone && (model(2, 0) || model(2, 1) || model(2, 3))
            && !(nsr.flags & QSGMaterial::NoBatching) && inheritsClipDepth(e.node);
    m_current_projection_matrix[0](2, 2) = planar ? 0.0f : m_zRangeValue;
    m_current_projection_matrix[0](2, 3) = m_prims[e.primIndex].z;
    m_current_resource_update_batch = rub;
    const auto resetBatch = qScopeGuard([this] { m_current_resource_update_batch = nullptr; });

    QSGMaterialShader::RenderState renderState = state(
            QSGMaterialShader::RenderState::DirtyMatrix
            | QSGMaterialShader::RenderState::DirtyOpacity);

    QVarLengthArray<QRhiShaderResourceBinding, 8> bindings;

    if (sd->ubufBinding >= 0) {
        m_current_uniform_data = &sd->masterUniformData;
        const bool changed = shader->updateUniformData(renderState, material, nullptr);
        m_current_uniform_data = nullptr;
        if (changed || e.needsPrepare) {
            const auto &data = sd->masterUniformData;
            auto &cache = rendererData(this, usesGlesOrderBuffer(m_orderBuf)).uniforms;
            const bool cached = qint64(e.ubufOffset) + data.size() <= cache.size();
            if (!cached || e.needsPrepare || QByteArrayView(cache).sliced(e.ubufOffset, data.size()) != data) {
                if (cached)
                    memcpy(cache.data() + e.ubufOffset, data.constData(), data.size());
                rub->updateDynamicBuffer(m_slowUbuf, e.ubufOffset, data);
            }
        }
        if (reusePipeline && !sd->combinedImageSamplerMask)
            return;
        bindings.append(Binding::uniformBuffer(sd->ubufBinding, sd->ubufStages, m_slowUbuf,
                                               e.ubufOffset, quint32(sd->masterUniformData.size())));
    }

    static_assert(QSGMaterialShaderPrivate::MAX_SHADER_RESOURCE_BINDINGS
                  == std::numeric_limits<quint32>::digits);
    for (auto mask = sd->combinedImageSamplerMask; mask; mask &= mask - 1) {
        const int binding = std::countr_zero(mask);
        const auto stages = sd->combinedImageSamplerBindings[binding];
        const int count = sd->combinedImageSamplerCount[binding];
        QVarLengthArray<QSGTexture *, 4> textures;
        textures.resize(count, nullptr);
        shader->updateSampledImage(renderState, binding, textures.data(), material, nullptr);

        const QShaderDescription::VariableType samplerType =
                sd->combinedImageSamplerType[binding];
        if (!(sd->warnedMissingQSGTextureBindings & (1u << binding))
                && textures.contains(nullptr)) {
            sd->warnedMissingQSGTextureBindings |= 1u << binding;
            qWarning("No QSGTexture provided from updateSampledImage() for the %s at "
                     "binding %d. This is wrong. Using a 2D dummy texture instead.",
                     samplerTypeName(samplerType), binding);
        }

        QVarLengthArray<Binding::TextureAndSampler, 4> texSamplers;
        texSamplers.reserve(count);
        for (QSGTexture *t : textures) {
            QRhiTexture *rhiTex = t ? t->rhiTexture() : nullptr;
            const auto desc = t ? QSGSamplerDescription::fromTexture(t) : QSGSamplerDescription{};
            auto *sampler = t ? cachedSampler(m_rhi, m_slowSamplers, desc, desc) : fallbackSampler(m_shared);
            if (!rhiTex) {
                if (t && !(sd->loggedDummyTextureBindings & (1u << binding))) {
                    sd->loggedDummyTextureBindings |= 1u << binding;
                    if (samplerType != QShaderDescription::Sampler2D) {
                        qWarning("No texture for the %s at binding %d, using a 2D dummy "
                                 "texture instead. Sampling from it will not give valid "
                                 "results.", samplerTypeName(samplerType), binding);
                    } else {
                        qCDebug(QSG_LOG_INFO, "No texture for the sampler2D at binding %d, "
                                              "using a dummy texture instead", binding);
                    }
                }
                rhiTex = m_shared->dummyTexture;
            }
            if (!sampler) {
                e.pipeline = nullptr;
                qCWarning(lcGpuRenderer, "Failed to create slow-path sampler");
                return;
            }
            texSamplers.append({ rhiTex, sampler });
        }
        if (!texSamplers.isEmpty()) {
            bindings.append(QRhiShaderResourceBinding::sampledTextures(
                    binding, stages, count, texSamplers.constData()));
        }
    }

    const auto previous = e.srb
            ? std::span(e.srb->cbeginBindings(), e.srb->cendBindings())
            : std::span<const Binding>{};
    if (!e.srb || !std::ranges::equal(bindings, previous)) {
        const bool sameLayout = e.srb && std::ranges::equal(bindings, previous, &Binding::isLayoutCompatible);
        if (!e.srb)
            e.srb = m_rhi->newShaderResourceBindings();
        e.srb->setBindings(bindings.cbegin(), bindings.cend());
        if (sameLayout)
            e.srb->updateResources();
        else if (!createSrb(e.srb, "slow-path srb")) {
            e.pipeline = nullptr;
            return;
        }
    }
    if (reusePipeline)
        return;
    e.pipeline = nullptr;

    using State = QSGMaterialShader::GraphicsPipelineState;
    State ps;
    ps.blendEnable = (material->flags() & QSGMaterial::Blending) || nsr.opacity <= 0.999f;
    ps.srcColor = ps.srcAlpha = State::One;
    ps.dstColor = ps.dstAlpha = State::OneMinusSrcAlpha;
    ps.opColor = ps.opAlpha = State::BlendOp::Add;
    ps.colorWrite = State::ColorMask(State::R | State::G | State::B | State::A);
    ps.cullMode = State::CullNone;
    ps.polygonMode = State::Fill;
    ps.separateBlendFactors = false;
    if (dynamicPipeline) {
        auto updated = ps;
        if (shader->updateGraphicsPipelineState(renderState, &updated, material, nullptr))
            ps = updated;
    }
    e.blendConstant = ps.blendConstant;

    const QSGGeometry *g = e.node->geometry();
    const auto topology = slowTopology(g->drawingMode(), m_rhi).value_or(QRhiGraphicsPipeline::Triangles);
    const bool wireframe = ps.polygonMode == State::Line
            && m_rhi->isFeatureSupported(QRhi::NonFillPolygonMode);
    const bool drawsLines = wireframe || topology == QRhiGraphicsPipeline::Lines
            || topology == QRhiGraphicsPipeline::LineStrip;
    const float lineWidth = drawsLines && m_rhi->isFeatureSupported(QRhi::WideLines)
            && g->lineWidth() > 0.0f ? g->lineWidth() : 1.0f;

    const auto srcAlpha = ps.separateBlendFactors ? ps.srcAlpha : ps.srcColor;
    const auto dstAlpha = ps.separateBlendFactors ? ps.dstAlpha : ps.dstColor;
    const quint64 stateKey = quint64(ps.blendEnable) | (quint64(ps.srcColor) << 1)
            | (quint64(ps.dstColor) << 7) | (quint64(srcAlpha) << 13)
            | (quint64(dstAlpha) << 19) | (quint64(ps.opColor) << 25)
            | (quint64(quint32(ps.colorWrite.toInt())) << 30) | (quint64(ps.cullMode) << 35)
            | (quint64(ps.opAlpha) << 40)
            | (quint64(invertFrontFace()) << 44) | (quint64(e.stencil) << 45)
            | (quint64(wireframe) << 46);
    QRhiVertexInputLayout layout;
    layout.setBindings({ { quint32(g->sizeOfVertex()) } });
    QVarLengthArray<QRhiVertexInputAttribute, 8> attrs;
    quint32 offset = 0;
    for (const auto &a : std::span(g->attributes(), size_t(g->attributeCount()))) {
        const auto attr = slowAttribute(a);
        if (!attr)
            return;
        attrs.append({ 0, a.position, attr->format, offset });
        offset += attr->size;
    }
    layout.setAttributes(attrs.cbegin(), attrs.cend());

    SlowPipelineKey key{ shader, quint32(topology), stateKey };
    while (auto *cached = m_slowPipelines.value(key)) {
        if (cached->lineWidth() == lineWidth && cached->vertexInputLayout() == layout) {
            e.pipeline = cached;
            e.needsPrepare = false;
            return;
        }
        key.stateKey += quint64(1) << 48;
    }

    auto pipeline = std::unique_ptr<QRhiGraphicsPipeline>(m_rhi->newGraphicsPipeline());
    setPipelineShaders(pipeline.get(), sd->shader(QShader::VertexStage), sd->shader(QShader::FragmentStage));
    pipeline->setVertexInputLayout(layout);
    pipeline->setTopology(topology);
    pipeline->setPolygonMode(wireframe ? QRhiGraphicsPipeline::Line : QRhiGraphicsPipeline::Fill);
    pipeline->setLineWidth(lineWidth);
    setPipelineTarget(pipeline.get(), e.srb, renderTarget());
    pipeline->setDepthTest(true);
    QRhiGraphicsPipeline::Flags flags = QRhiGraphicsPipeline::UsesScissor;
    if (e.stencil) {
        flags |= QRhiGraphicsPipeline::UsesStencilRef;
        setStencilOps(pipeline.get(), { .compareOp = QRhiGraphicsPipeline::Equal });
    }
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.enable = ps.blendEnable;
    blend.srcColor = QRhiGraphicsPipeline::BlendFactor(ps.srcColor);
    blend.dstColor = QRhiGraphicsPipeline::BlendFactor(ps.dstColor);
    blend.srcAlpha = QRhiGraphicsPipeline::BlendFactor(srcAlpha);
    blend.dstAlpha = QRhiGraphicsPipeline::BlendFactor(dstAlpha);
    blend.opColor = QRhiGraphicsPipeline::BlendOp(ps.opColor);
    blend.opAlpha = QRhiGraphicsPipeline::BlendOp(ps.opAlpha);
    blend.colorWrite = QRhiGraphicsPipeline::ColorMask(int(ps.colorWrite));
    const std::array factors{ blend.srcColor, blend.dstColor, blend.srcAlpha, blend.dstAlpha };
    if (std::ranges::any_of(factors, needsBlendConstant))
        flags |= QRhiGraphicsPipeline::UsesBlendConstants;
    pipeline->setFlags(flags);
    pipeline->setTargetBlends({ blend });
    pipeline->setCullMode(QRhiGraphicsPipeline::CullMode(ps.cullMode));
    pipeline->setFrontFace(invertFrontFace() ? QRhiGraphicsPipeline::CW
                                             : QRhiGraphicsPipeline::CCW);
    if (!pipeline->create()) {
        qCWarning(lcGpuRenderer, "Failed to create slow-path pipeline");
        return;
    }
    e.pipeline = pipeline.release();
    m_slowPipelines.insert(key, e.pipeline);
    e.needsPrepare = false;
}

void Renderer::prepareSlowElements(QRhiResourceUpdateBatch *rub)
{
    if (m_slowElems.empty())
        return;

    bool bufferChanged = false;
    if (!ensureBufferCapacity(m_rhi, m_slowUbuf, QRhiBuffer::Dynamic,
                              QRhiBuffer::UniformBuffer, m_slowUbufBytes, bufferChanged)) {
        m_sceneReady = false;
        return;
    }
    if (bufferChanged)
        markAllSlowElementsDirty();

    prepareStencilChains(rub);
#if defined(Q_OS_ANDROID)
    const auto hidden = hiddenBlocks(this, usesGlesOrderBuffer(m_orderBuf), m_order.size());
    if (!hidden.empty() && m_slowElems.size() >= QuadBlock::MinQuads) {
        for (auto run : m_runs) {
            if (!run.slow || !QuadBlock::trim(run.base, run.count, hidden))
                continue;
            for (quint32 i : std::span(m_order).subspan(run.base, run.count))
                prepareSlowElement(m_slowElems[m_primSlow[i]], rub);
        }
        return;
    }
#endif
    for (SlowElement &e : m_slowElems)
        prepareSlowElement(e, rub);
}

static constexpr quint32 stencilMatrixBytes = 16 * sizeof(float);
static constexpr quint32 stencilPointBytes = 160;

static bool ensureStencilBindings(QRhi *rhi, QRhiBuffer *&ubuf, QRhiShaderResourceBindings *&srb,
                                  bool &dirty, quint64 bytes, quint32 range = stencilMatrixBytes)
{
    if (!ensureBufferCapacity(rhi, ubuf, QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer,
                              bytes + range - stencilMatrixBytes, dirty))
        return false;
    const auto binding = Binding::uniformBufferWithDynamicOffset(0, Binding::VertexStage, ubuf, range);
    if (srb && !dirty && *srb->cbeginBindings() == binding)
        return true;
    if (!srb)
        srb = rhi->newShaderResourceBindings();
    srb->setBindings({ binding });
    if (!createSrb(srb, "stencil clip srb"))
        return false;
    dirty = false;
    return true;
}

void Renderer::prepareStencilChains(QRhiResourceUpdateBatch *rub)
{
    if (m_clips.empty())
        return;
    if (!m_stencilChains.isEmpty() && std::ranges::all_of(m_slowElems, [this](const SlowElement &e) {
            return !e.stencil || m_stencilChains.contains(m_states[e.stateIndex].clipIndex);
        }))
        return;
    m_stencilChains.clear();
    int refCounter = 0;

    std::vector<quint8> vdata, idata, udata;
    quint32 range = stencilMatrixBytes;
    const quint32 ubufAlign = m_rhi->ubufAlignment();

    for (SlowElement &e : m_slowElems) {
        const quint32 clipIndex = m_states[e.stateIndex].clipIndex;
        const bool stencil = clipIndex != ClipNone && m_clipChainHasNonAabb[clipIndex];
        if (std::exchange(e.stencil, stencil) != stencil)
            e.needsPrepare = true;
        if (!stencil)
            continue;
        if (auto it = m_stencilChains.find(clipIndex); it != m_stencilChains.end()) {
            e.stencilRef = it->testRef;
            continue;
        }

        StencilChain chain;
        QVarLengthArray<quint32, 8> recs;
        for (quint32 i = clipIndex; i != ClipNone; i = m_clips[i].parentIndex) {
            if (!m_clips[i].rectangular || m_resolvedClips[i].kind != 0)
                recs.append(i);
        }
        constexpr int maxRef = std::numeric_limits<quint8>::max();
        if (recs.isEmpty() || recs.size() > maxRef) {
            qCWarning(lcGpuRenderer, "Invalid stencil clip depth: %d", int(recs.size()));
            continue;
        }
        if (recs.size() > maxRef - refCounter) {
            if (!m_stencilChains.contains(ClipNone)) {
                QSGGeometry triangle(QSGGeometry::defaultAttributes_Point2D(), 3);
                triangle.setDrawingMode(QSGGeometry::DrawTriangles);
                StencilDrawCall reset;
                reset.ps = stencilPipelineFor(&triangle, true);
                if (!reset.ps)
                    continue;
                constexpr float vertices[] = { -1, -1, 3, -1, -1, 3 };
                reset.vertexCount = 3;
                reset.stencilRef = 0;
                reset.vbufOffset = appendBytes(vdata, vertices, sizeof(vertices), 4);
                reset.ubufOffset = appendBytes(udata, QMatrix4x4().constData(), 16 * sizeof(float), ubufAlign);
                m_stencilChains[ClipNone].draws.append(reset);
            }
            refCounter = 0;
        }
        const int base = refCounter + 1;
        chain.draws.reserve(recs.size());
        for (quint32 index : std::views::reverse(recs)) {
            const int j = int(chain.draws.size());
            const ClipRecord &rec = m_clips[index];
            const QSGGeometry *g = rec.node->geometry();
            if (!g || !g->attributeCount() || !g->vertexCount())
                break;

            StencilDrawCall dc;
            dc.ps = stencilPipelineFor(g, j == 0);
            if (!dc.ps)
                break;
            dc.stencilRef = j == 0 ? base : base + j - 1;

            std::tie(dc.vbufOffset, dc.ibufOffset) = appendSlowGeometry(*g, m_rhi, dc, vdata, idata);
            const QMatrix4x4 m = projectionMatrix(0) * (m_roots[rec.rootIndex].abs * rec.local);
            dc.ubufOffset = appendBytes(udata, m.constData(), stencilMatrixBytes, ubufAlign);
            if (g->drawingMode() == QSGGeometry::DrawPoints && m_rhi->isFeatureSupported(QRhi::VertexShaderPointSize)) {
                range = stencilPointBytes;
                udata.resize(dc.ubufOffset + size_t(range));
            }

            chain.draws.append(dc);
        }
        if (chain.draws.size() != recs.size())
            continue;
        chain.testRef = base + chain.draws.size() - 1;
        refCounter = chain.testRef;
        e.stencilRef = chain.testRef;
        m_stencilChains.emplace(clipIndex, std::move(chain));
    }

    if (udata.empty())
        return;

    bool changed = false;
    if (!ensureBufferCapacity(m_rhi, m_stencilVbuf, QRhiBuffer::Dynamic, QRhiBuffer::VertexBuffer,
                              vdata.size(), changed)
            || (!idata.empty() && !ensureBufferCapacity(m_rhi, m_stencilIbuf, QRhiBuffer::Dynamic,
                                                       QRhiBuffer::IndexBuffer, idata.size(), changed))
            || !ensureStencilBindings(m_rhi, m_stencilUbuf, m_stencilSrb, m_stencilSrbDirty, udata.size(), range)) {
        m_stencilChains.clear();
        return;
    }

    rub->updateDynamicBuffer(m_stencilVbuf, 0, quint32(vdata.size()), vdata.data());
    if (!idata.empty())
        rub->updateDynamicBuffer(m_stencilIbuf, 0, quint32(idata.size()), idata.data());
    rub->updateDynamicBuffer(m_stencilUbuf, 0, quint32(udata.size()), udata.data());
}

QRhiGraphicsPipeline *Renderer::stencilPipelineFor(const QSGGeometry *g, bool first)
{
    const auto topology = slowTopology(g->drawingMode(), m_rhi);
    const auto attr = slowAttribute(g->attributes()[0]);
    if (!topology || !attr)
        return nullptr;

    const StencilPipelineKey key{ quint32(*topology), quint32(attr->format),
                                  quint32(g->sizeOfVertex()), first };
    if (auto *cached = m_stencilPipelines.value(key))
        return cached;

    QShader points;
    const bool pointSize = *topology == QRhiGraphicsPipeline::Points
            && m_rhi->isFeatureSupported(QRhi::VertexShaderPointSize);
    QShader &vertex = pointSize ? points : m_shared->stencilVs;
    if (!ensureShader(vertex, pointSize ? ":/qt-project.org/scenegraph/shaders_ng/visualization.vert.qsb"_L1
                                        : ":/qt-project.org/scenegraph/shaders_ng/stencilclip.vert.qsb"_L1)
            || !ensureShader(m_shared->stencilFs, ":/qt-project.org/scenegraph/shaders_ng/stencilclip.frag.qsb"_L1))
        return nullptr;
    if (pointSize) {
        const auto desc = vertex.description();
        const auto blocks = desc.uniformBlocks();
        if (blocks.size() != 1 || blocks.front().binding != 0 || quint32(blocks.front().size) > stencilPointBytes
                || blocks.front().members.isEmpty() || blocks.front().members.front().offset != 0
                || blocks.front().members.front().type != QShaderDescription::Mat4
                || !std::ranges::contains(desc.outputBuiltinVariables(), QShaderDescription::PointSizeBuiltin,
                                          &QShaderDescription::BuiltinVariable::type))
            return nullptr;
    }
    if (!m_stencilSrb && !ensureStencilBindings(m_rhi, m_stencilUbuf, m_stencilSrb, m_stencilSrbDirty,
                                               stencilMatrixBytes))
        return nullptr;

    auto ps = std::unique_ptr<QRhiGraphicsPipeline>(m_rhi->newGraphicsPipeline());
    ps->setFlags(QRhiGraphicsPipeline::UsesStencilRef);
    ps->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend{ .colorWrite = {} } });
    using Op = QRhiGraphicsPipeline::StencilOpState;
    constexpr Op replace{ .passOp = QRhiGraphicsPipeline::Replace };
    constexpr Op increment{ .passOp = QRhiGraphicsPipeline::IncrementAndClamp,
                            .compareOp = QRhiGraphicsPipeline::Equal };
    setStencilOps(ps.get(), first ? replace : increment);
    ps->setTopology(*topology);
    setPipelineShaders(ps.get(), vertex, m_shared->stencilFs);
    QRhiVertexInputLayout inputLayout;
    inputLayout.setBindings({ QRhiVertexInputBinding(quint32(g->sizeOfVertex())) });
    inputLayout.setAttributes({ QRhiVertexInputAttribute(0, 0, attr->format, 0) });
    ps->setVertexInputLayout(inputLayout);
    setPipelineTarget(ps.get(), m_stencilSrb, renderTarget());
    if (!ps->create()) {
        qCWarning(lcGpuRenderer, "Failed to create stencil clip pipeline");
        return nullptr;
    }
    m_stencilPipelines.insert(key, ps.get());
    return ps.release();
}

static void drawGeometry(QRhiCommandBuffer *cb, const auto &draw, QRhiBuffer *vbuf, quint32 vbOffset,
                         QRhiBuffer *ibuf, quint32 ibOffset)
{
    const QRhiCommandBuffer::VertexInput vin(vbuf, vbOffset);
    if (draw.indexCount > 0) {
        cb->setVertexInput(0, 1, &vin, ibuf, ibOffset, draw.indexFormat);
        cb->drawIndexed(draw.indexCount);
    } else {
        cb->setVertexInput(0, 1, &vin);
        cb->draw(draw.vertexCount);
    }
}

void Renderer::stampStencilChain(StencilChain &chain, const QRhiViewport &viewport)
{
    if (!m_stencilSrb)
        return;
    QRhiCommandBuffer *cb = renderTarget().cb;
    QRhiGraphicsPipeline *lastPs = nullptr;
    for (const StencilDrawCall &dc : chain.draws) {
        if (dc.ps != lastPs) {
            cb->setGraphicsPipeline(dc.ps);
            cb->setViewport(viewport);
            lastPs = dc.ps;
        }
        const QRhiCommandBuffer::DynamicOffset dynOfs(0, dc.ubufOffset);
        cb->setShaderResources(m_stencilSrb, 1, &dynOfs);
        cb->setStencilRef(dc.stencilRef);
        drawGeometry(cb, dc, m_stencilVbuf, dc.vbufOffset, m_stencilIbuf, dc.ibufOffset);
    }
}

void Renderer::drawSlowElement(const SlowElement &e, const QRhiViewport &viewport)
{
    const auto scissor = scissorForClip(m_states[e.stateIndex].clipIndex);
    if (isEmptyScissor(scissor) && !e.stencil && isInternalRect(*e.node))
        return;
    if (!e.pipeline || !e.srb) {
        m_sceneReady = false;
        return;
    }
    QRhiCommandBuffer *cb = renderTarget().cb;
    cb->setGraphicsPipeline(e.pipeline);
    if (e.pipeline->flags().testFlag(QRhiGraphicsPipeline::UsesBlendConstants))
        cb->setBlendConstants(e.blendConstant);
    cb->setViewport(viewport);
    cb->setScissor(scissor);
    if (e.stencil)
        cb->setStencilRef(e.stencilRef);
    cb->setShaderResources(e.srb);
    drawGeometry(cb, e, m_slowVbuf, e.vbOffset, m_slowIbuf, e.ibOffset);
}

void Renderer::drawRenderNode(const SlowElement &e, const QRhiViewport &viewport)
{
    QSGRenderNodePrivate *rd = QSGRenderNodePrivate::get(e.renderNode);

    RenderNodeState state;
    state.m_projectionMatrix = &rd->m_projectionMatrix[0];
    state.m_scissorRect = intersectScissors(m_states[e.stateIndex].clipIndex, m_clips,
                                             m_resolvedClips, m_resolvedClipDeviceRects);

    QRhiCommandBuffer *cb = renderTarget().cb;
    state.m_stencilValue = e.stencil ? e.stencilRef : 0;
    cb->setViewport(viewport);
    if (state.scissorEnabled()) {
        const QRect r = state.scissorRect() & QRect(QPoint(), deviceRect().size());
        cb->setScissor({r.x(), r.y(), r.width(), r.height()});
    }
    const bool needsExternal = !e.renderNode->flags().testFlag(QSGRenderNode::NoExternalRendering);
    if (needsExternal)
        cb->beginExternal();
    e.renderNode->render(&state);
    if (needsExternal)
        cb->endExternal();
    rd->m_matrix = nullptr;
    rd->m_clip_list = nullptr;
}

quint32 Renderer::pushClip(QSGClipNode *clip, const BuildContext &ctx)
{
    if (ctx.clipIndex == ClipUnsupported)
        return ClipUnsupported;

    const bool rectangular = clip->isRectangular();
    if (!rectangular) {
        const QSGGeometry *g = clip->geometry();
        if (!g || g->vertexCount() <= 0 || g->attributeCount() <= 0
                || !slowTopology(g->drawingMode(), m_rhi))
            return ClipUnsupported;
    }

    for (quint32 slot = ctx.rootSlot; slot && !m_roots[slot].hasClipsBelow; slot = m_roots[slot].parentSlot)
        m_roots[slot].hasClipsBelow = true;

    const quint32 index = quint32(m_clips.size());
    m_clips.emplace_back(clip->clipRect(), ctx.local, ctx.rootSlot, ctx.clipIndex, clip, rectangular);
    m_clipNodeToIndex.insert(clip, index);
    m_clipChainHasNonAabb.push_back(0);
    m_clipChainHasNonRect.push_back(!rectangular
            || (ctx.clipIndex != ClipNone && m_clipChainHasNonRect[ctx.clipIndex]));
    return index;
}

bool Renderer::resolveClip(size_t i, const QRect &deviceRect, const QMatrix4x4 &proj,
                           const QMatrix4x4 &invProj)
{
    const ClipRecord &c = m_clips[i];
    const quint32 oldKind = m_resolvedClips[i].kind;
    if (!c.rectangular) {
        m_resolvedClips[i] = ResolvedClip{{-1e30f, -1e30f, 1e30f, 1e30f}, {}, {}, {},
                                          c.parentIndex, 0, 0, 0};
        m_resolvedClipDeviceRects[i] = QRect();
        return true;
    }

    const QMatrix4x4 sceneMatrix = m_roots[c.rootIndex].abs * c.local;
    const QMatrix4x4 m = proj * sceneMatrix;

    const bool noRotate = qFuzzyIsNull(m(0, 1)) && qFuzzyIsNull(m(1, 0));
    const bool isRotate90 = qFuzzyIsNull(m(0, 0)) && qFuzzyIsNull(m(1, 1));
    if ((!noRotate && !isRotate90) || !qFuzzyIsNull(m(3, 0)) || !qFuzzyIsNull(m(3, 1))) {
        bool invertible;
        const auto inv = sceneMatrix.toTransform().inverted(&invertible);
        const QRectF bounds = invertible ? c.bbox : QRectF(0, 0, -1, -1);
        m_resolvedClips[i] = ResolvedClip{
            {float(bounds.left()), float(bounds.top()), float(bounds.right()), float(bounds.bottom())},
            {float(inv.m11()), float(inv.m21()), 0, float(inv.m31())},
            {float(inv.m12()), float(inv.m22()), 0, float(inv.m32())},
            {float(inv.m13()), float(inv.m23()), 0, float(inv.m33())},
            c.parentIndex, 1, 0, 0
        };
        if (oldKind != 1)
            m_runClipsStale = true;
        m_resolvedClipDeviceRects[i] = QRect();
        return true;
    }

    const qreal invW = m(3, 3) != 0 ? 1 / m(3, 3) : 0;
    const auto interval = [&](int row, int extent) {
        const int axis = noRotate ? row : 1 - row;
        const auto pixel = [&](qreal edge) {
            const qreal ndc = (edge * m(row, axis) + m(row, 3)) * invW;
            constexpr int limit = std::numeric_limits<int>::max() / 2;
            const qreal px = (ndc + 1) * extent * 0.5;
            return qRound(std::clamp(std::isnan(px) ? 0 : px, qreal(-limit), qreal(limit)));
        };
        return std::minmax({pixel(axis ? c.bbox.top() : c.bbox.left()),
                            pixel(axis ? c.bbox.bottom() : c.bbox.right())});
    };
    const auto [x1, x2] = interval(0, deviceRect.width());
    const auto [y1, y2] = interval(1, deviceRect.height());
    const QRect devRect(x1, y1, x2 - x1, y2 - y1);
    if (!m_slowElems.empty() && m_slowElems.size() == m_prims.size()) {
        m_resolvedClipDeviceRects[i] = devRect;
        m_resolvedClips[i].kind = 0;
        m_resolvedClips[i].parentIndex = c.parentIndex;
        return true;
    }
    if (!m_runClipsStale && m_resolvedClipDeviceRects[i].isEmpty() != devRect.isEmpty()
            && usesGlesRecords(m_rhi, m_orderBuf))
        m_runClipsStale = true;
    m_resolvedClipDeviceRects[i] = devRect;

    const QRect vp = deviceViewport(*this);
    const auto scenePoint = [&](int x, int y) {
        return vp.isEmpty() ? QPointF()
                : invProj.map(QPointF((double(x) - vp.x()) * 2.0 / vp.width() - 1,
                                     (double(y) - vp.y()) * 2.0 / vp.height() - 1));
    };
    const QPointF s0 = scenePoint(x1, y1);
    const QPointF s1 = scenePoint(x2, y2);
    m_resolvedClips[i] = ResolvedClip{{float(qMin(s0.x(), s1.x())), float(qMin(s0.y(), s1.y())),
                                       float(qMax(s0.x(), s1.x())), float(qMax(s0.y(), s1.y()))},
                                      {}, {}, {}, c.parentIndex, 0, 0, 0};
    if (oldKind != 0)
        m_runClipsStale = true;
    return true;
}

bool Renderer::resolveClips()
{
    m_clipsNeedResolveUpload = true;
    return resolvePatchedClips(false);
}

bool Renderer::resolvePatchedClips(bool rootsChanged)
{
    const bool full = m_clipsNeedResolveUpload || m_resolvedClips.size() != m_clips.size();
    if (full) {
        m_resolvedClips.resize(m_clips.size());
        m_resolvedClipDeviceRects.resize(m_clips.size());
        m_clipsNeedResolveUpload = true;
    }
    if (m_clips.empty())
        return true;
    const QRect deviceRect = this->deviceRect();
    const QMatrix4x4 proj = projectionMatrixWithNativeNDC(0);
    const QMatrix4x4 invProj = proj.inverted();
#if defined(Q_OS_ANDROID)
    std::span<const QuadBlock> groups;
    if (m_anyClipPatched && !m_slowElems.empty())
        rendererData(this, usesGlesRecords(m_rhi, m_orderBuf)).blocks.clear();
    if (m_clips.size() >= 4 * QuadBlock::Size && !m_slowElems.empty() && m_rhi->backend() == QRhi::Vulkan) {
        auto &blocks = deferredQuadPipelines[this].clipBlocks;
        if (full || m_anyClipPatched) {
            blocks.clear();
        } else if (rootsChanged && m_slowElems.size() == m_prims.size() && m_nodeToSlow.isEmpty()
                   && canTrimBlocks(proj.constData(), viewportRect(), deviceRect)) {
            QuadBlock::extend(blocks, m_clips.size(), [&](QuadBlock &block, size_t j) {
                return block.include(m_clips[j]);
            });
            groups = blocks;
        }
    }
    bool hidden = false;
#else
    constexpr bool hidden = false;
#endif
    for (size_t i = 0; i < m_clips.size(); ++i) {
        const ClipRecord &c = m_clips[i];
#if defined(Q_OS_ANDROID)
        if (i % QuadBlock::Size == 0)
            hidden = i / QuadBlock::Size < groups.size()
                    && groups[i / QuadBlock::Size].outside(m_roots, proj.constData());
#endif
        if (full || (m_anyClipPatched && m_clipPatched[i])
                || (rootsChanged && m_rootChanged[c.rootIndex])) {
            if (hidden) {
                m_resolvedClips[i].kind = 0;
                m_resolvedClipDeviceRects[i] = {};
            } else if (!resolveClip(i, deviceRect, proj, invProj)) {
                return false;
            }
            if (!full)
                m_dirtyClips.add(quint32(i));
        }
        m_clipChainHasNonAabb[i] = !c.rectangular || m_resolvedClips[i].kind != 0
                || (c.parentIndex != ClipNone && m_clipChainHasNonAabb[c.parentIndex]);
    }
    return true;
}

quint32 Renderer::allocatePrimSlots(quint32 count)
{
    auto best = m_freeSpans.end();
    for (auto it = m_freeSpans.begin(); it != m_freeSpans.end(); ++it) {
        if (it->capacity < count || (best != m_freeSpans.end() && it->capacity >= best->capacity))
            continue;
        best = it;
        if (it->capacity == count)
            break;
    }
    m_livePrimSlots += count;
    if (best != m_freeSpans.end()) {
        const quint32 first = best->firstPrim;
        best->firstPrim += count;
        best->capacity -= count;
        if (!best->capacity)
            m_freeSpans.erase(best);
        return first;
    }

    const quint32 first = quint32(m_prims.size());
    const quint32 size = first + count;
    m_prims.resize(size);
    m_primTex.resize(size);
    m_primSet.resize(size, AnySet);
    m_primIsOpaque.resize(size, 0);
    m_primIsCore.resize(size, 0);
    m_arenaRefs.resize(size);
    m_primSlow.resize(size, SlowNone);
    return first;
}

quint32 Renderer::allocateStateSlot()
{
    if (!m_freeStates.empty()) {
        const quint32 s = m_freeStates.back();
        m_freeStates.pop_back();
        return s;
    }
    m_states.push_back(NodeStateRecord());
    return quint32(m_states.size() - 1);
}

static constexpr int textureSlotIndex(const PrimRecord &prim, bool bindless)
{
    return bindless ? int((prim.kindTex >> 13) & 0x3ffu) : int((prim.kindTex >> 8) & 0xfu);
}

void Renderer::freeSpan(const PrimSpan &span)
{
    for (quint32 p = span.firstPrim; p < span.firstPrim + span.capacity; ++p) {
        const quint32 set = m_primSet[p];
        if (m_primTex[p].texture && set != AnySet && set < quint32(m_textureSets.size())) {
            TextureSet &ts = m_textureSets[set];
            const int slot = textureSlotIndex(m_prims[p], bool(ts.page));
            if (slot < ts.refs.size() && ts.refs[slot] && --ts.refs[slot] == 0)
                releaseTextureSlot(ts, slot);
        }
        m_primTex[p] = TexRef();
        m_primSet[p] = AnySet;
        const ArenaRef &ref = m_arenaRefs[p];
        if (ref.topology != ArenaTopology::None) {
            m_arenaWasteBytes += size_t(ref.vertexCount) * arenaStrideFor(ref.family);
            if (ref.indexCount > 0) {
                m_arenaWasteBytes += size_t(ref.indexCount)
                        * arenaIndexBytes(arenaIndexFormatFor(ref.family));
            }
            m_arenaRefs[p] = ArenaRef();
        }
        m_gradientWasteWords += m_prims[p].gradientStopWords();
        m_primSlow[p] = SlowNone;
    }
    m_freeSpans.push_back({ span.firstPrim, span.capacity });
    m_freeStates.push_back(span.stateIndex);
    m_livePrimSlots -= span.capacity;
}

void Renderer::releaseTextureSlot(TextureSet &set, int slot)
{
    if (set.page) {
        set.page->textureSlots.remove(set.entries[slot].source);
        set.page->freeSlots.append(slot);
    }
    updateTextureSlot(set, slot, nullptr);
    set.entries[slot] = {};
}

void Renderer::updateTextureSlot(TextureSet &set, int slot, QRhiTexture *texture)
{
    set.entries[slot].texture = texture;
    set.entries[slot].textureId = texture ? texture->globalResourceId() : 0;
    if (!set.page)
        m_textureSetSrbsDirty = true;
    else if (set.page->table)
        set.page->dirtySlots.insert(slot);
}

void Renderer::retargetTextureEntries(const void *source, QRhiTexture *newTexture)
{
#if defined(Q_OS_WIN)
    m_runClipsStale |= m_vertexClipping && !m_clips.empty();
#endif
    const auto textureId = newTexture->globalResourceId();
    for (TextureSet &set : m_textureSets) {
        if (set.page) {
            const int slot = set.page->textureSlots.value(source, -1);
            if (slot >= 0 && set.entries[slot].textureId != textureId)
                updateTextureSlot(set, slot, newTexture);
            continue;
        }
        for (int slot = 0; slot < set.entries.size(); ++slot) {
            const TexRef &entry = set.entries[slot];
            if (entry.source == source && entry.texture && entry.textureId != textureId)
                updateTextureSlot(set, slot, newTexture);
        }
    }
}

static bool conflictingSampler(std::span<const TexRef> entries, const QRhiTexture *texture,
                               const QRhiSampler *sampler)
{
    return texture && std::ranges::any_of(entries, [texture, sampler](const TexRef &entry) {
        return entry.texture == texture && entry.sampler != sampler;
    });
}

bool Renderer::TextureSet::hasSamplerConflict(const QRhiTexture *texture,
                                              const QRhiSampler *sampler) const
{
    return conflictingSampler(entries, texture, sampler);
}

static bool matchesTextureSlot(const TexRef &entry, const TexRef &tex)
{
    return entry == tex && entry.glyphCache == tex.glyphCache
            && (!tex.glyphCache || entry.source == tex.source);
}

void Renderer::assignBindlessTextureSlot(quint32 p, bool existingOnly)
{
    constexpr quint32 materialMask = 0x1fffu;
    const TexRef &tex = m_primTex[p];
    PrimRecord &prim = m_prims[p];
    if (tex.glyphCache && p && m_primSet[p - 1] != AnySet
            && prim.stateIndex == m_prims[p - 1].stateIndex && matchesTextureSlot(m_primTex[p - 1], tex)) {
        m_primSet[p] = m_primSet[p - 1];
        prim.kindTex = (prim.kindTex & materialMask) | (m_prims[p - 1].kindTex & ~materialMask);
        ++m_textureSets[m_primSet[p]].refs[textureSlotIndex(prim, true)];
        return;
    }
    int pageIndex = -1;
    int slot = -1;
    for (int i = 0; i < int(m_textureSets.size()); ++i) {
        const TextureSet &set = m_textureSets[i];
        const BindlessPage &page = *set.page;
        slot = page.textureSlots.value(tex.source, -1);
        if (slot >= 0) {
            pageIndex = i;
            break;
        }
        if (!existingOnly && pageIndex < 0
                && (set.entries.size() < texturesPerPage || !page.freeSlots.isEmpty()))
            pageIndex = i;
    }
    if (existingOnly && slot < 0)
        return;
    if (pageIndex < 0) {
        pageIndex = int(m_textureSets.size());
        m_textureSets.emplace_back().page = std::make_unique<BindlessPage>();
    }
    TextureSet &set = m_textureSets[pageIndex];
    BindlessPage &page = *set.page;
    if (slot < 0) {
        if (page.freeSlots.isEmpty() || set.entries.size() < page.textureRange.width()) {
            slot = set.entries.size();
            set.entries.append({});
            set.refs.append(0);
        } else {
            slot = page.freeSlots.takeFirst();
        }
        page.textureSlots.insert(tex.source, slot);
        set.entries[slot] = tex;
        updateTextureSlot(set, slot, tex.texture);
    } else if (set.entries[slot].textureId != tex.textureId) {
        retargetTextureEntries(tex.source, tex.texture);
    }
    set.entries[slot].glyphCache = tex.glyphCache;
    int sampler = m_shared->bindlessSamplers.indexOf(tex.sampler);
    if (sampler < 0) {
        sampler = m_shared->bindlessSamplers.size();
        Q_ASSERT(sampler < samplerCapacity);
        m_shared->bindlessSamplers.append(tex.sampler);
    }
    ++set.refs[slot];
    m_primSet[p] = quint32(pageIndex);
    prim.kindTex = (prim.kindTex & materialMask) | (quint32(slot) << 13) | (quint32(sampler) << 23);
}

static qsizetype appendTextureEntry(auto &sets, size_t &setIndex, const TexRef &tex,
                                    bool checkSamplerConflicts)
{
    auto *set = &sets[setIndex];
    if (set->entries.size() >= int(texSlotsPerSet)
            || (checkSamplerConflicts && set->hasSamplerConflict(tex.texture, tex.sampler))) {
        if (++setIndex == sets.size())
            sets.emplace_back();
        set = &sets[setIndex];
    }
    set->entries.append(tex);
    set->refs.append(0);
    return set->entries.size() - 1;
}

static void bindTextureSlot(auto &sets, size_t setIndex, qsizetype slot, const TexRef &tex,
                            quint32 &primSet, PrimRecord &prim)
{
    auto &set = sets[setIndex];
    if (set.entries[slot].source != tex.source)
        set.entries[slot].source = nullptr;
    ++set.refs[slot];
    primSet = quint32(setIndex);
    prim.kindTex = (prim.kindTex & ~0xf00u) | (quint32(slot) << 8);
}

void Renderer::assignIncrementalTextureSlot(quint32 p)
{
    const TexRef &tex = m_primTex[p];
    const bool checkSamplerConflicts = m_rhi->backend() == QRhi::OpenGLES2;
    struct Slot { size_t set = 0; qsizetype index = -1; };
    Slot vacant, match;
    bool shared = false;
    for (size_t s = 0; s < m_textureSets.size(); ++s) {
        const TextureSet &set = m_textureSets[s];
        qsizetype hole = -1;
        for (qsizetype e = 0; e < set.entries.size(); ++e) {
            const TexRef &entry = set.entries[e];
            if (!entry.texture) {
                if (hole < 0)
                    hole = e;
            } else if (matchesTextureSlot(entry, tex)) {
                if (entry.source == tex.source)
                    return bindTextureSlot(m_textureSets, s, e, tex, m_primSet[p], m_prims[p]);
                if (match.index < 0)
                    match = { s, e };
            } else if (tex.source && entry.textureId != tex.textureId) {
                if (entry.source == tex.source)
                    return;
                shared |= !entry.source && !tex.glyphCache;
            }
        }
        if (match.index < 0 && vacant.index < 0 && hole >= 0
                && (!checkSamplerConflicts || !set.hasSamplerConflict(tex.texture, tex.sampler)))
            vacant = { s, hole };
    }
    if (shared && std::ranges::any_of(m_paintOrder, [&](quint32 i) {
            if (m_primSet[i] == AnySet || m_primTex[i].source != tex.source)
                return false;
            const auto &set = m_textureSets[m_primSet[i]];
            return set.entries[textureSlotIndex(m_prims[i], false)].textureId != tex.textureId;
        }))
        return;
    if (match.index >= 0)
        return bindTextureSlot(m_textureSets, match.set, match.index, tex, m_primSet[p], m_prims[p]);
    if (vacant.index >= 0) {
        m_textureSets[vacant.set].entries[vacant.index] = tex;
    } else {
        vacant.set = m_textureSets.size() - 1;
        vacant.index = appendTextureEntry(m_textureSets, vacant.set, tex, checkSamplerConflicts);
    }
    m_textureSetSrbsDirty = true;
    bindTextureSlot(m_textureSets, vacant.set, vacant.index, tex, m_primSet[p], m_prims[p]);
}

static float assignPaintDepth(std::span<const quint32> order, std::span<PrimRecord> prims, auto touch)
{
    const float range = 1.0f / float(order.size() + 1);
    quint32 k = 0;
    for (quint32 p : order) {
        prims[p].z = 1.0f - float(++k) * range;
        touch(p);
    }
    return range;
}

void Renderer::assignIncrementalZ()
{
    const quint32 n = quint32(m_paintOrder.size());
    const auto zAt = [this](quint32 k) { return m_prims[m_paintOrder[k]].z; };
    float prevZ = 1.0f;
    quint32 k = 0;
    while (k < n) {
        if (const float z = zAt(k); z >= 0.0f) {
            if (z >= prevZ)
                break;
            prevZ = z;
            ++k;
            continue;
        }
        quint32 j = k + 1;
        while (j < n && zAt(j) < 0.0f)
            ++j;
        const float nextZ = j < n ? zAt(j) : 0.0f;
        const float step = (prevZ - nextZ) / float(j - k + 1);
        if (nextZ >= prevZ || step < 1e-7f)
            break;
        for (; k < j; ++k) {
            const quint32 p = m_paintOrder[k];
            prevZ -= step;
            m_prims[p].z = prevZ;
            m_dirtyPrims.add(p);
        }
    }
    if (k < n)
        m_zRangeValue = assignPaintDepth(m_paintOrder, m_prims, [this](quint32 p) { m_dirtyPrims.add(p); });
}

void Renderer::buildSceneFromNode(QSGNode *root, BuildContext initial, QRhiResourceUpdateBatch *rub)
{
    QVarLengthArray<BuiltPrim, 16> built;
    QVarLengthArray<quint32, shaderTextureCount> pendingTextures;
    constexpr quint32 maxDepthSlots = 1u << (std::numeric_limits<float>::digits - 1);
    struct Gap { quint32 end, padding; };
    QVarLengthArray<Gap, 16> gaps;
    quint32 padding = 0;
    const auto visit = [&](this const auto &self, QSGNode *node, BuildContext ctx) -> void {
        if (node->isSubtreeBlocked()) {
            qCDebug(lcGpuRenderer, "blocked subtree at %p type %d", (void *) node, int(node->type()));
            return;
        }

        switch (node->type()) {
        case QSGNode::TransformNodeType: {
            QSGTransformNode *t = static_cast<QSGTransformNode *>(node);
            if (m_promotedRoots.contains(t)) {
                const auto [it, inserted] = m_nodeToRootSlot.tryEmplace(t, quint32(m_roots.size()));
                const quint32 slot = it.value();
                if (ctx.rootSlot > slot) {
                    m_structuralAbort = true;
                    return;
                }
                RootInfo &root = inserted ? m_roots.emplace_back() : m_roots[slot];
                root.node = t;
                root.parentSlot = ctx.rootSlot;
                root.hasClipsBelow = false;
                root.local = ctx.local * t->matrix();
                root.lastVisit = m_walkGeneration;
                const QMatrix4x4 abs = m_roots[ctx.rootSlot].abs * root.local;
                ctx.rootScaleChanged = false;
                if (inserted || abs != root.abs) {
                    ctx.rootScaleChanged = !inserted && !sameScale(abs, root.abs);
                    root.abs = abs;
                    m_dirtyRoots.add(slot);
                }
                ctx.rootSlot = slot;
                ctx.local = QMatrix4x4();
            } else if (!t->matrix().isIdentity()) {
                ctx.local = ctx.local * t->matrix();
            }
            break;
        }
        case QSGNode::OpacityNodeType:
            ctx.opacity *= static_cast<QSGOpacityNode *>(node)->opacity();
            break;
        case QSGNode::ClipNodeType:
            ctx.clipIndex = pushClip(static_cast<QSGClipNode *>(node), ctx);
            break;
        case QSGNode::GeometryNodeType: {
            QSGGeometryNode *gn = static_cast<QSGGeometryNode *>(node);
            if (!gn->geometry() || !gn->geometry()->vertexCount())
                break;
            const auto pushSpanOrder = [this](const PrimSpan &span) {
                for (quint32 i = 0; i < span.capacity; ++i)
                    m_paintOrder.push_back(span.firstPrim + i);
            };
            const auto storePrim = [&](quint32 p, const PrimRecord &prim, const TexRef &tex,
                                       bool opaque, bool core, const ArenaRef &ref) {
                m_prims[p] = prim;
                m_primTex[p] = tex;
                m_primSet[p] = AnySet;
                m_primIsOpaque[p] = opaque ? 1 : 0;
                m_primIsCore[p] = core ? 1 : 0;
                m_primSlow[p] = SlowNone;
                m_arenaRefs[p] = ref;
                if (m_structuralWalk && tex.texture) {
                    if (m_shared->bindlessLayout)
                        assignBindlessTextureSlot(p);
                    else
                        pendingTextures.append(p);
                }
            };
            if (ctx.clipIndex == ClipUnsupported) {
                qCDebug(lcGpuRenderer, "skip: geometry node %p under unsupported clip", (void *) gn);
                ++m_skippedNodes;
                break;
            }
            if (ctx.opacity < 0.001f) {
                m_opacityCulledNodes.insert(gn);
                break;
            }
            const bool forceSlow = ctx.clipIndex != ClipNone
                    && m_clipChainHasNonRect[ctx.clipIndex];

            if (m_structuralWalk) {
                const auto it = m_nodeToPrim.find(gn);
                if (it != m_nodeToPrim.end() && !forceSlow && !m_dirtyPrimNodes.contains(gn)) {
                    PrimSpan &span = it.value();
                    span.lastVisit = m_walkGeneration;
                    NodeStateRecord &state = m_states[span.stateIndex];
                    const bool rootChanged = state.rootIndex != ctx.rootSlot;
                    const bool xformChanged = rootChanged
                            || memcmp(state.xform, ctx.local.constData(), 16 * sizeof(float)) != 0;
                    const bool scaleChanged = ctx.rootScaleChanged || rootChanged
                            || (xformChanged && stateChangeAffectsScale(
                                    m_prims[span.firstPrim].kindTex & 0xffu, state.xform,
                                    ctx.local));
                    const float opacity = span.primCount == 1
                            && m_arenaRefs[span.firstPrim].topology == ArenaTopology::None
                            ? quadOpacity(gn, m_prims[span.firstPrim].kindTex, ctx.opacity) : ctx.opacity;
                    if (xformChanged || state.opacity != opacity || state.clipIndex != ctx.clipIndex) {
                        const bool opaque = opacity > 0.999f;
                        if (opaque != (state.opacity > 0.999f)) {
                            for (quint32 p = span.firstPrim; p < span.firstPrim + span.primCount; ++p)
                                m_primIsOpaque[p] = opaque && (m_prims[p].kindTex & BaseOpaqueBit);
                        }
                        state = makeStateRecord(ctx.local, opacity, ctx.clipIndex, ctx.rootSlot);
                        m_dirtyStates.add(span.stateIndex);
                    }
                    if (scaleChanged)
                        refreshScaleDependentPrims(gn, span, ctx.local);
                    pushSpanOrder(span);
                    break;
                }
                if (forceSlow) {
                    m_structuralAbort = true;
                    return;
                }
                if (it != m_nodeToPrim.end()) {
                    freeSpan(it.value());
                    m_nodeToPrim.erase(it);
                }
            }

            built.clear();
            const QMatrix4x4 abs = m_roots[ctx.rootSlot].abs * ctx.local;
            if (forceSlow || requiresMaterialShader(*gn, !m_subpixelTextSupported) || !buildPrimsForNode(gn, abs, rub, &built)) {
                if (m_structuralWalk) {
                    m_structuralAbort = true;
                    return;
                }
                if (!addSlowElement(gn, nullptr, ctx))
                    ++m_skippedNodes;
                break;
            }
            if (built.isEmpty())
                break;

            const quint32 stateIndex = allocateStateSlot();
            const float opacity = applyFlatColor(gn, built, ctx.opacity);
            m_states[stateIndex] =
                    makeStateRecord(ctx.local, opacity, ctx.clipIndex, ctx.rootSlot);

            const bool slackable = m_slackNodes.contains(gn) && std::ranges::all_of(built, [](const BuiltPrim &bp) {
                return bp.arenaTopology == ArenaTopology::None && !bp.baseOpaque;
            });

            PrimSpan span;
            span.primCount = quint32(built.size());
            span.capacity = span.primCount + (slackable ? qMin(64u, span.primCount / 2 + 8) : 0);
            span.stateIndex = stateIndex;
            span.firstPrim = allocatePrimSlots(span.capacity);
            span.lastVisit = m_walkGeneration;
            for (quint32 bi = 0; bi < span.primCount; ++bi) {
                const BuiltPrim &bp = built[bi];
                const quint32 p = span.firstPrim + bi;
                PrimRecord prim = bp.prim;
                prim.stateIndex = stateIndex;
                prim.kindTex |= bp.baseOpaque ? BaseOpaqueBit : 0;
                prim.z = -1.0f;

                ArenaRef ref;
                if (bp.arenaTopology != ArenaTopology::None) {
                    ref.topology = bp.arenaTopology;
                    ref.family = bp.arenaFamily;
                    ref.vertexCount = bp.arenaVertexCount;
                    ref.indexCount = bp.arenaIndexCount;
                    writeArena<ArenaWrite::Append>(bp, ref, m_arenaVertexData, m_arenaIndexData,
                                                   m_dirtyArenaVerts, m_dirtyArenaIndices);
                }
                storePrim(p, prim, bp.tex, bp.baseOpaque && ctx.opacity > 0.999f, bp.promotedCore, ref);
            }

            const quint32 last = span.firstPrim + span.primCount - 1;
            for (quint32 i = span.primCount; i < span.capacity; ++i) {
                const quint32 p = span.firstPrim + i;
                PrimRecord placeholder = m_prims[last];
                std::ranges::fill(placeholder.rect, 0.0f);
                placeholder.color = 0;
                placeholder.extra[3] = 0.0f;
                storePrim(p, placeholder, m_primTex[last], false, false, ArenaRef());
            }
            if (m_structuralWalk) {
                m_dirtyStates.add(stateIndex);
                m_dirtyPrims.add(span.firstPrim, span.firstPrim + span.capacity - 1);
            }
            pushSpanOrder(span);
            m_nodeToPrim.insert(gn, span);
            break;
        }
        case QSGNode::RenderNodeType:
            if (m_structuralWalk) {
                m_structuralAbort = true;
                return;
            }
            if (ctx.clipIndex == ClipUnsupported
                    || !addSlowElement(nullptr, static_cast<QSGRenderNode *>(node), ctx)) {
                ++m_skippedNodes;
            }
            break;
        default:
            break;
        }

        const bool clip = node->type() == QSGNode::ClipNodeType && !m_structuralWalk;
        const quint32 start = clip ? quint32(m_paintOrder.size()) + padding : 0;
        for (QSGNode *child = node->firstChild(); child; child = child->nextSibling()) {
            if (m_structuralAbort)
                return;
            self(child, ctx);
        }
        if (clip) {
            const auto end = quint32(m_paintOrder.size());
            padding = std::min(maxDepthSlots, padding + std::max(4u, (end + padding - start) / 4));
            gaps.emplace_back(end, padding);
        }
    };
    visit(root, initial);
    if (m_structuralWalk) {
        if (m_structuralAbort)
            return;
        m_nodeToPrim.removeIf([this](decltype(m_nodeToPrim)::iterator it) {
            if (it->lastVisit == m_walkGeneration)
                return false;
            freeSpan(it.value());
            return true;
        });
        if (std::cmp_less_equal(pendingTextures.size(), shaderTextureCount)) {
            auto it = pendingTextures.cbegin();
            for (; it != pendingTextures.cend(); ++it) {
                assignIncrementalTextureSlot(*it);
                if (m_primSet[*it] == AnySet)
                    break;
            }
            if (it == pendingTextures.cend())
                return;
        }
        QHash<const void *, const TexRef *> fresh;
        fresh.reserve(pendingTextures.size());
        for (quint32 p : pendingTextures) {
            if (const TexRef &tex = m_primTex[p]; tex.source)
                fresh.insert(tex.source, &tex);
        }
        for (quint32 p : m_paintOrder) {
            if (m_primSet[p] == AnySet)
                continue;
            TexRef &tex = m_primTex[p];
            const auto &set = m_textureSets[m_primSet[p]];
            const auto &bound = set.entries[textureSlotIndex(m_prims[p], false)];
            const TexRef *current = fresh.value(tex.source, &bound);
            tex.texture = current->texture;
            tex.textureId = current->textureId;
        }
        return assignZAndTextureSets();
    }

    const auto count = quint32(m_paintOrder.size());
    if (m_slowElems.empty() || gaps.isEmpty() || quint64(count) + padding >= maxDepthSlots) {
        m_zRangeValue = assignPaintDepth(m_paintOrder, m_prims, [](quint32) {});
        return;
    }
    const double range = 1.0 / (count + padding);
    m_zRangeValue = float(range);
    if (gaps.back().end != count)
        gaps.emplace_back(count, padding);
    quint32 k = 0, offset = 0;
    for (auto [end, cumulative] : gaps) {
        for (; k < end; ++k)
            m_prims[m_paintOrder[k]].z = 1.0f - float((k + 1 + offset) * range);
        offset = cumulative;
    }
}

void Renderer::assignZAndTextureSets()
{
    m_primSet.resize(m_prims.size(), AnySet);
    if (m_shared->bindlessLayout) {
        if (m_textureSets.empty()) {
            m_textureSets.emplace_back().page = std::make_unique<BindlessPage>();
        } else {
            for (TextureSet &set : m_textureSets)
                std::ranges::fill(set.refs, 0);
            for (quint32 p : m_paintOrder) {
                if (m_primTex[p].texture)
                    assignBindlessTextureSlot(p, true);
            }
            for (TextureSet &set : m_textureSets) {
                for (int slot = 0; slot < set.entries.size(); ++slot) {
                    if (set.entries[slot].texture && !set.refs[slot])
                        releaseTextureSlot(set, slot);
                }
            }
        }
        for (quint32 p : m_paintOrder) {
            if (m_primTex[p].texture && m_primSet[p] == AnySet)
                assignBindlessTextureSlot(p);
        }
        return;
    }

    for (TextureSet &set : m_textureSets)
        clearAll(set.entries, set.refs);
    if (m_textureSets.empty())
        m_textureSets.emplace_back();
    size_t setIndex = 0;
    const bool checkSamplerConflicts = m_rhi->backend() == QRhi::OpenGLES2;
    m_textureSetSrbsDirty = true;

    for (const quint32 i : m_paintOrder) {
        const TexRef &tex = m_primTex[i];
        if (!tex.texture)
            continue;
        const auto &entries = m_textureSets[setIndex].entries;
        const auto it = std::ranges::find_if(entries, [&](const TexRef &entry) {
            return matchesTextureSlot(entry, tex);
        });
        const qsizetype slot = it != entries.end() ? it - entries.begin()
                : appendTextureEntry(m_textureSets, setIndex, tex, checkSamplerConflicts);
        if (m_primSet[i] != AnySet && textureSlotIndex(m_prims[i], false) != slot)
            m_dirtyPrims.add(i);
        bindTextureSlot(m_textureSets, setIndex, slot, tex, m_primSet[i], m_prims[i]);
    }
}

bool Renderer::hasDepthUnawareRenderNode() const
{
    return std::ranges::any_of(m_nodeToSlow, [this](quint32 i) {
        return !m_slowElems[i].renderNode->flags().testFlag(QSGRenderNode::DepthAwareRendering);
    });
}

void Renderer::buildDrawList()
{
    while (m_textureSets.size() > 1) {
        TextureSet &last = m_textureSets.back();
        if (last.page ? !last.page->textureSlots.isEmpty() : std::ranges::any_of(last.entries, &TexRef::texture))
            break;
        releaseTextureSet(last);
        m_textureSets.pop_back();
    }
    const quint32 paintCount = quint32(m_paintOrder.size());

    const bool noOpaquePass = hasDepthUnawareRenderNode();
    if (noOpaquePass != m_noOpaquePass) {
        qCDebug(lcGpuRenderer, "opaque pass %s: render node without DepthAwareRendering %s",
                noOpaquePass ? "disabled" : "re-enabled",
                noOpaquePass ? "present" : "gone");
        m_noOpaquePass = noOpaquePass;
    }

    m_order.clear();
    m_order.reserve(paintCount);
    m_runs.clear();
    m_hasSubpixelRuns = false;
    m_runClipsStale = true;

    const auto addPrims = [this](bool opaquePass) {
        Run run;
        run.base = quint32(m_order.size());
        run.setIndex = AnySet;
        run.opaque = opaquePass;

        const auto flushRun = [this, &run]() {
            if (run.count > 0) {
                m_hasSubpixelRuns |= run.hasSubpixelText;
                if (run.setIndex == AnySet)
                    run.setIndex = m_runs.empty() ? 0 : m_runs.back().setIndex;
                m_runs.push_back(run);
                run.setIndex = AnySet;
                run.base += run.count;
                run.count = 0;
                run.hasSubpixelText = false;
            }
        };

        const auto handlePrim = [this, &run, &flushRun](quint32 i) {
            const ArenaTopology topo = m_arenaRefs[i].topology;
            ArenaFamily family = m_arenaRefs[i].family;
            if (m_curveUnified && family == ArenaFamily::CurveStroke)
                family = ArenaFamily::CurveFill;
            const bool slow = m_primSlow[i] != SlowNone;
            const quint32 primSet = m_primSet[i];
            const bool newSet = primSet != AnySet && run.setIndex != AnySet && primSet != run.setIndex;
            if (topo != run.arenaTopology || family != run.arenaFamily || slow != run.slow || newSet) {
                flushRun();
                run.arenaTopology = topo;
                run.arenaFamily = family;
                run.slow = slow;
            }
            if (primSet != AnySet)
                run.setIndex = primSet;
            run.hasSubpixelText |= (m_prims[i].kindTex & 0xffu) == quint32(MaterialKind::SdfTextSubpixel);
            m_order.push_back(i);
            ++run.count;
        };

        if (opaquePass) {
            auto buckets = std::span(m_opaqueBuckets).first<ArenaFamilyCount * 2>();
            for (auto &bucket : buckets)
                bucket.clear();
            for (quint32 i : std::views::reverse(m_paintOrder)) {
                if (!m_primIsOpaque[i])
                    continue;
                Q_ASSERT(m_primSlow[i] == SlowNone);
                const auto &ref = m_arenaRefs[i];
                if (ref.topology == ArenaTopology::None)
                    handlePrim(i);
                else
                    buckets[quint32(ref.family) * 2 + (ref.topology == ArenaTopology::Triangles)].push_back(i);
            }
            for (const auto &bucket : buckets)
                std::ranges::for_each(bucket, handlePrim);
        } else {
            for (quint32 i : m_paintOrder) {
                if ((m_noOpaquePass || !m_primIsOpaque[i]) && !m_primIsCore[i])
                    handlePrim(i);
            }
        }
        flushRun();
    };

    const bool loneRoundedRect = paintCount == 2 && m_primIsCore[m_paintOrder[1]]
            && !m_primIsOpaque[m_paintOrder[0]]
            && (m_prims[m_paintOrder[0]].kindTex & 0xffu) == quint32(MaterialKind::RoundedRect)
            && m_prims[m_paintOrder[0]].stateIndex == m_prims[m_paintOrder[1]].stateIndex
            && renderTarget().rt && renderTarget().rt->resourceType() == QRhiResource::TextureRenderTarget;
    if (!m_noOpaquePass && !loneRoundedRect)
        addPrims(true);
    addPrims(false);
    buildArenaIndirectData();
}

void Renderer::classifyRunClips()
{
    auto *gles = usesGlesRecords(m_rhi, m_orderBuf) ? &glesRecords[this] : nullptr;
    auto *deferred = !gles && canDeferQuadPipelines(m_rhi) ? &deferredQuadPipelines[this] : nullptr;
#if defined(Q_OS_WIN)
    auto &fragmentClips = (deferred ? *deferred : deferredQuadPipelines[this]).fragmentClips;
    QBitArray nearest;
    if (m_vertexClipping && !m_clips.empty()) {
        const auto projection = projectionMatrixWithNativeNDC(0);
        const auto vp = viewportRect();
        const bool pixelGrid = !vp.isEmpty() && mapsAabbToAabb(projection)
                && !projection(0, 2) && !projection(1, 2)
                && std::abs(projection(0, 0)) == 2.0f / vp.width()
                && std::abs(projection(1, 1)) == 2.0f / vp.height()
                && std::abs(projection(0, 3)) == 1 && std::abs(projection(1, 3)) == 1;
        for (quint32 i : m_order) {
            const auto kind = MaterialKind(m_prims[i].kindTex & 0xffu);
            if (kind != MaterialKind::Texture && kind != MaterialKind::AtlasTexture)
                continue;
            const auto &prim = m_prims[i];
            const auto &state = m_states[prim.stateIndex];
            const auto clip = state.clipIndex;
            if (clip == ClipNone || m_primSet[i] == AnySet)
                continue;
            const auto &set = m_textureSets[m_primSet[i]];
            const auto &tex = set.entries[textureSlotIndex(prim, bool(set.page))];
            if (!tex.texture || !samplesNearest(tex.sampler))
                continue;
            if (pixelGrid && pixelTranslation(state.xform)
                    && pixelTranslation(m_roots[state.rootIndex].abs.constData())
                    && !prim.uvRect[0] && !prim.uvRect[1] && prim.uvRect[2] == 1 && prim.uvRect[3] == 1
                    && nearestSampleIsStable(prim.rect[0], prim.rect[2], tex.texture->pixelSize().width())
                    && nearestSampleIsStable(prim.rect[1], prim.rect[3], tex.texture->pixelSize().height()))
                continue;
            if (nearest.isEmpty())
                nearest.resize(qsizetype(m_clips.size()));
            nearest.setBit(clip);
        }
    }
    for (qsizetype i = 0; i < nearest.size(); ++i) {
        const auto parent = m_clips[i].parentIndex;
        if (parent != ClipNone && nearest.testBit(parent))
            nearest.setBit(i);
    }
    if (nearest != fragmentClips) {
        fragmentClips = std::move(nearest);
        m_clipsNeedResolveUpload = true;
    }
#endif
    unsigned quadRequired = 0;
    unsigned subpixelRequired = 0;
    quint64 arenaRequired = 0;
    bool simpleOpaque = deferred && canSpecializeOpaqueQuads(m_rhi) && !m_shared->bindlessLayout;
    static_assert(ArenaFamilyCount * 8 <= 64);
    for (Run &run : m_runs) {
        run.hasClips = false;
        if (run.slow)
            continue;
        const auto order = std::span(m_order).subspan(run.base, run.count);
        if (!m_clips.empty()) {
            const NodeStateRecord *checked = nullptr;
            for (quint32 i : order) {
                const auto &state = m_states[m_prims[i].stateIndex];
                if (state.clipIndex == ClipNone || &state == checked)
                    continue;
                if (!m_vertexClipping || run.arenaTopology != ArenaTopology::None
#if defined(Q_OS_WIN)
                        || (!fragmentClips.isEmpty() && fragmentClips.testBit(state.clipIndex))
#endif
                        || m_clipChainHasNonAabb[state.clipIndex] || !mapsAabbToAabb(state.xform)
                        || !mapsAabbToAabb(m_roots[state.rootIndex].abs)) {
                    run.hasClips = true;
                    break;
                }
                checked = &state;
            }
        }
        if (!gles && !deferred)
            continue;
        if (run.arenaTopology == ArenaTopology::None) {
            const unsigned bit = 1u << (2u * unsigned(!run.hasClips) + unsigned(!run.opaque));
            (deferred && run.hasSubpixelText ? subpixelRequired : quadRequired) |= bit;
            if (simpleOpaque && run.opaque && !run.hasClips)
                simpleOpaque = std::ranges::all_of(order, [this](quint32 i) {
                    return isSimpleQuadMaterial(m_prims[i].kindTex);
                });
        } else if (deferred) {
            const unsigned index = unsigned(run.arenaFamily) * 8
                    + 4 * unsigned(run.arenaTopology != ArenaTopology::TriangleStrip)
                    + 2 * unsigned(run.opaque) + unsigned(!run.hasClips);
            arenaRequired |= quint64(1) << index;
        }
    }
    if (deferred) {
        if (m_noOpaquePass) {
            quadRequired |= quadRequired >> 1;
            arenaRequired |= arenaRequired << 2;
        }
        auto &state = *deferred;
#if defined(Q_OS_ANDROID)
        auto &ranges = state.scissors;
        const bool wasEmpty = ranges.empty();
        ranges.clear();
        if (m_rhi->backend() == QRhi::Vulkan && m_vertexClipping && !m_shared->bindlessLayout
                && (quadRequired & 0xcu) && !m_clips.empty()
                && !m_textureSets.empty() && !m_textureSets.front().entries.empty()
                && std::ranges::all_of(m_runs, [](const Run &r) {
                    return !r.slow && !r.hasClips && r.arenaTopology == ArenaTopology::None;
                })
                && mapsAabbToAabb(projectionMatrixWithNativeNDC(0))) {
            bool textured = false;
            quint32 offset = 0;
            for (quint32 i : m_order) {
                const auto &prim = m_prims[i];
                const auto kind = MaterialKind(prim.kindTex & 0xffu);
                const quint32 clip = m_states[prim.stateIndex].clipIndex;
                if (kind != MaterialKind::Texture && kind != MaterialKind::FlatColor) {
                    ranges.clear();
                    break;
                }
                textured |= kind == MaterialKind::Texture;
                if (ranges.empty() || ranges.back().clip != clip)
                    ranges.append({clip, offset});
                ranges.back().end = ++offset;
            }
            if (!textured || (ranges.size() == 1 && ranges.front().clip == ClipNone))
                ranges.clear();
        }
        if (m_cullEnabled && m_order.size() >= m_cullThreshold && wasEmpty != ranges.empty())
            m_drawListUploadPending = true;
#endif
        const auto demand = std::tuple(quadRequired, simpleOpaque, subpixelRequired, arenaRequired);
        auto cached = std::tie(state.required, state.simpleOpaque, state.subpixelRequired, state.arenaRequired);
        state.resolved &= !m_runs.empty() && cached == demand;
        cached = demand;
    }
    if (gles) {
        auto &records = *gles;
        records.resolved = false;
        records.requiredPipelines = quadRequired;
        records.classifyMaterials(m_order, m_prims, m_primIsOpaque);
#if defined(Q_OS_ANDROID)
        if (quadRequired && records.usesOnlyFirstSampler && std::ranges::any_of(m_slowElems, [](const SlowElement &e) {
                return e.node && isDistanceFieldText(e.node->activeMaterial());
            }))
            records.usesOnlyFirstSampler = false;
#endif
        const bool compactClip = records.sceneIsCompact && (quadRequired & 3u);
        records.usesScissor = (records.sceneIsBasic || compactClip)
                && mapsAabbToAabb(projectionMatrixWithNativeNDC(0));
        clearAll(records.shaderClipRuns, records.scissors);
        QBitArray shaderClipStates;
        if (records.usesScissor && (quadRequired & 3u)) {
            constexpr int MaxSmallSplits = 16;
            const QRect viewport = viewportRect();
            const qint64 smallArea = qint64(viewport.width()) * viewport.height() / 64;
            int smallSplits = 0;
            const auto canScissor = [&](const Run &run) {
                quint32 previous = ClipUnsupported;
                for (quint32 j = run.base; j < run.base + run.count; ++j) {
                    const quint32 clip = m_states[m_prims[m_order[j]].stateIndex].clipIndex;
                    if (clip == previous)
                        continue;
                    if (j != run.base) {
                        if (compactClip)
                            return false;
                        if (clip != ClipNone) {
                            const auto &rect = m_resolvedClipDeviceRects[clip];
                            if (qint64(rect.width()) * rect.height() < smallArea && ++smallSplits > MaxSmallSplits)
                                return false;
                        }
                        records.scissors.append({previous, j});
                    }
                    previous = clip;
                    int depth = 0;
                    for (quint32 i = clip; i != ClipNone; i = m_resolvedClips[i].parentIndex) {
                        if (++depth > 32 || m_resolvedClips[i].kind != 0 || !m_clips[i].rectangular
                                || m_resolvedClipDeviceRects[i].isEmpty())
                            return false;
                    }
                }
                if (!compactClip)
                    records.scissors.append({previous, run.base + run.count});
                return true;
            };
            bool anyScissor = false;
            for (size_t i = 0; i < m_runs.size(); ++i) {
                const Run &run = m_runs[i];
                if (!run.hasClips || run.slow)
                    continue;
                if (canScissor(run)) {
                    anyScissor = true;
                    continue;
                }
                if (!compactClip || m_runs.size() == 1) {
                    records.usesScissor = false;
                    records.scissors.clear();
                    break;
                }
                if (records.shaderClipRuns.isEmpty())
                    records.shaderClipRuns.resize(qsizetype(m_runs.size()));
                records.shaderClipRuns.setBit(qsizetype(i));
            }
            if (compactClip && !anyScissor)
                records.usesScissor = false;
            if (anyScissor && !records.shaderClipRuns.isEmpty()) {
                shaderClipStates.resize(qsizetype(m_states.size()));
                for (size_t i = 0; i < m_runs.size(); ++i) {
                    if (!records.shaderClipRuns.testBit(qsizetype(i)))
                        continue;
                    const Run &run = m_runs[i];
                    for (quint32 prim : std::span(m_order).subspan(run.base, run.count))
                        shaderClipStates.setBit(m_prims[prim].stateIndex);
                }
            }
        }
        if (shaderClipStates != records.shaderClipStates && !m_states.empty())
            m_dirtyStates.add(0, quint32(m_states.size() - 1));
        records.shaderClipStates = std::move(shaderClipStates);
    }
    m_runClipsStale = false;
}

void Renderer::buildArenaIndirectData()
{
    clearAll(m_arenaIndirectData, m_arenaSpans);
    if (!m_arenaMdiEnabled || m_arenaVertexData.empty())
        return;

    const auto append = [this](const auto &cmd) {
        const auto bytes = std::bit_cast<std::array<quint8, sizeof(cmd)>>(cmd);
        m_arenaIndirectData.insert(m_arenaIndirectData.end(), bytes.begin(), bytes.end());
    };

    for (Run &run : m_runs) {
        run.firstArenaSpan = quint32(m_arenaSpans.size());
        run.arenaSpanCount = 0;
        if (run.slow || run.arenaTopology == ArenaTopology::None)
            continue;
        ArenaSpan *span = nullptr;
        for (quint32 primIndex : std::span(m_order).subspan(run.base, run.count)) {
            const ArenaRef &ref = m_arenaRefs[primIndex];
            const bool indexed = ref.indexCount > 0;
            if (!span || span->indexed != indexed)
                span = &m_arenaSpans.emplace_back(quint32(m_arenaIndirectData.size()), 0u, indexed,
                                                 run.arenaFamily, run.arenaTopology);
            if (indexed)
                append(QRhiIndexedIndirectDrawCommand
                        { ref.indexCount, 1, ref.firstIndex, qint32(ref.firstVertex), primIndex });
            else
                append(QRhiIndirectDrawCommand { ref.vertexCount, 1, ref.firstVertex, primIndex });
            ++span->count;
        }
        run.arenaSpanCount = quint32(m_arenaSpans.size()) - run.firstArenaSpan;
    }
}

void Renderer::syncRootMatrixData()
{
    m_rootMatrixData.resize(m_roots.size() * 16);
    for (size_t i = 0; i < m_roots.size(); ++i)
        memcpy(m_rootMatrixData.data() + i * 16, m_roots[i].abs.constData(), 16 * sizeof(float));
}

void Renderer::rebuildScene(QRhiResourceUpdateBatch *rub)
{
    clearAll(m_prims, m_primTex, m_primSet, m_paintOrder, m_primIsOpaque, m_primIsCore,
             m_arenaRefs, m_primSlow, m_arenaVertexData, m_arenaIndexData, m_gradientStopData);
    QVarLengthArray<std::unique_ptr<QRhiShaderResourceBindings>, 8> oldBindings;
    oldBindings.reserve(qsizetype(m_slowElems.size()));
    for (SlowElement &e : m_slowElems)
        oldBindings.emplace_back(std::exchange(e.srb, nullptr));
    clearAll(m_slowElems, m_slowVertexData, m_slowIndexData, m_nodeToSlow);
    m_slowUbufBytes = 0;
    clearAll(m_states, m_clips, m_clipNodeToIndex, m_clipChainHasNonAabb, m_clipChainHasNonRect,
             m_roots, m_nodeToPrim, m_nodeToRootSlot, m_opacityCulledNodes, m_freeSpans, m_freeStates);
    m_roots.emplace_back();
    m_skippedNodes = 0;
    m_livePrimSlots = 0;
    m_arenaWasteBytes = 0;
    m_gradientWasteWords = 0;
    m_structuralWalk = false;
    m_structuralAbort = false;
    ++m_walkGeneration;

    if (qEnvironmentVariableIsSet("QSG_GPU_DUMP"))
        QSGNodeDumper::dump(rootNode());
    buildSceneFromNode(rootNode(), BuildContext(), rub);

    if (m_slowUbuf && m_slowUbufBytes <= m_slowUbuf->size()) {
        for (auto [e, srb] : std::views::zip(m_slowElems, oldBindings)) {
            if (!srb || srb->bindingCount() != 1 || !e.shader || !e.ubufSize)
                continue;
            const auto *sd = QSGMaterialShaderPrivate::get(e.shader);
            if (sd->ubufBinding >= 0
                    && *srb->cbeginBindings() == Binding::uniformBuffer(
                            sd->ubufBinding, sd->ubufStages, m_slowUbuf, e.ubufOffset, e.ubufSize))
                e.srb = srb.release();
        }
    }

    assignZAndTextureSets();
    if (!m_slowElems.empty())
        m_paintOrder.erase(std::ranges::unique(m_paintOrder).begin(), m_paintOrder.end());
    buildDrawList();
    syncRootMatrixData();
    resolveClips();

    m_needsFullRebuild = false;
    m_needsStructuralUpdate = false;
    m_fullUploadPending = true;
    m_drawListUploadPending = false;
    clearAll(m_dirtyStateRoots, m_dirtyPrimNodes);
    m_dirtyPrims.reset();
    m_dirtyStates.reset();
    m_dirtyRoots.reset();

    if (std::exchange(m_lastLoggedSkippedNodes, m_skippedNodes) != m_skippedNodes
            && m_skippedNodes > 0) {
        qCDebug(lcGpuRenderer,
                "%d node(s) with unsupported geometry/material/clip skipped this frame",
                m_skippedNodes);
    }
}

void Renderer::structuralUpdateScene(QRhiResourceUpdateBatch *rub)
{
    const bool fragmented =
            (m_prims.size() > 4096 && size_t(m_livePrimSlots) * 2 < m_prims.size())
            || (m_arenaWasteBytes > 65536 && m_arenaWasteBytes * 2 > m_arenaVertexData.size())
            || (m_gradientWasteWords > 1024
                && m_gradientWasteWords * 2 > m_gradientStopData.size())
            || (m_roots.size() > 64
                && size_t(m_nodeToRootSlot.size() + 1) * 2 < m_roots.size());
    if (m_needsFullRebuild || !m_slowElems.empty() || fragmented || m_nodeToPrim.isEmpty())
        return rebuildScene(rub);

    ++m_walkGeneration;
    m_structuralAbort = false;
    m_structuralWalk = true;
    clearAll(m_paintOrder, m_opacityCulledNodes, m_clips, m_clipNodeToIndex,
             m_clipChainHasNonAabb, m_clipChainHasNonRect);
    m_skippedNodes = 0;

    buildSceneFromNode(rootNode(), BuildContext(), rub);
    m_structuralWalk = false;
    if (m_structuralAbort) {
        qCDebug(lcGpuRenderer, "structural walk fell back to a full rebuild");
        return rebuildScene(rub);
    }

    m_nodeToRootSlot.removeIf([this](decltype(m_nodeToRootSlot)::iterator it) {
        auto &root = m_roots[it.value()];
        if (root.lastVisit == m_walkGeneration)
            return false;
        root.node = nullptr;
        return true;
    });

    assignIncrementalZ();
    buildDrawList();
    syncRootMatrixData();
    if (!resolveClips())
        return rebuildScene(rub);

    m_needsStructuralUpdate = false;
    m_drawListUploadPending = true;
    clearAll(m_dirtyStateRoots, m_dirtyPrimNodes);
    qCDebug(lcGpuRenderer, "structural update: %d live spans, %d free spans, %d ordered prims",
            int(m_nodeToPrim.size()), int(m_freeSpans.size()), int(m_paintOrder.size()));
}

bool Renderer::computeInheritedState(QSGNode *node, quint32 *rootSlot, QMatrix4x4 *local,
                                     float *opacity) const
{
    QVarLengthArray<const QSGTransformNode *, 16> transforms;
    *rootSlot = 0;
    *opacity = 1.0f;
    for (; node && node != rootNode(); node = node->parent()) {
        if (node->type() == QSGNode::OpacityNodeType) {
            *opacity *= static_cast<QSGOpacityNode *>(node)->opacity();
        } else if (!*rootSlot && node->type() == QSGNode::TransformNodeType) {
            auto *transform = static_cast<QSGTransformNode *>(node);
            *rootSlot = m_nodeToRootSlot.value(transform, 0);
            if (!*rootSlot && !transform->matrix().isIdentity())
                transforms.append(transform);
        }
    }
    if (!node)
        return false;
    *local = QMatrix4x4();
    for (const auto *transform : std::views::reverse(transforms))
        *local *= transform->matrix();
    return true;
}

void Renderer::patchRootMatrix(quint32 slot, const QMatrix4x4 &newLocal)
{
    m_roots[slot].local = newLocal;
    m_pendingRootPatches.push_back(slot);
}

void Renderer::patchClip(quint32 clipIndex, const QMatrix4x4 &local)
{
    ClipRecord &c = m_clips[clipIndex];
    const QRectF rect = c.node->clipRect();
    if (c.local == local && memcmp(&c.bbox, &rect, sizeof(rect)) == 0)
        return;
    c.bbox = rect;
    c.local = local;
    if (m_clipPatched.size() != m_clips.size())
        m_clipPatched.assign(m_clips.size(), 0);
    m_clipPatched[clipIndex] = 1;
    m_anyClipPatched = true;
}

bool Renderer::finishStatePatches()
{
    bool clippedRootsChanged = false;
    if (!m_pendingRootPatches.empty()) {
        bool rootsChanged = false;
        const quint32 rootCount = quint32(m_roots.size());
        m_rootChanged.assign(rootCount, 0);
        quint32 first = rootCount;
        for (quint32 slot : m_pendingRootPatches) {
            m_rootChanged[slot] = 1;
            first = qMin(first, slot);
        }
        m_pendingRootPatches.clear();

        for (quint32 s = first; s < rootCount; ++s) {
            RootInfo &root = m_roots[s];
            if (!m_rootChanged[s] && !m_rootChanged[root.parentSlot])
                continue;
            const QMatrix4x4 abs = m_roots[root.parentSlot].abs * root.local;
            if (abs == root.abs) {
                m_rootChanged[s] = 0;
                continue;
            }
            if (m_vertexClipping && !m_clips.empty() && !m_runClipsStale
                    && clipMappingChanged(root.abs.constData(), abs))
                m_runClipsStale = true;
            const bool scaleChanged = !sameScale(root.abs, abs);
            root.abs = abs;
            memcpy(m_rootMatrixData.data() + s * 16, abs.constData(), 16 * sizeof(float));
            m_dirtyRoots.add(s);
            m_rootChanged[s] = 1;
            rootsChanged = true;
            clippedRootsChanged |= root.hasClipsBelow;
            if (root.node && scaleChanged)
                refreshScaleDependentPrimsBelow(root.node, s);
        }

        if (rootsChanged) {
            for (SlowElement &e : m_slowElems) {
                if (m_rootChanged[m_states[e.stateIndex].rootIndex])
                    e.needsPrepare = true;
            }
        }
    }

    if (!clippedRootsChanged && !m_anyClipPatched)
        return true;
    const bool ok = resolvePatchedClips(clippedRootsChanged);
    discardStatePatches();
    return ok;
}

void Renderer::discardStatePatches()
{
    m_pendingRootPatches.clear();
    if (std::exchange(m_anyClipPatched, false))
        std::ranges::fill(m_clipPatched, 0);
}

void Renderer::refreshScaleDependentPrimsBelow(QSGNode *node, quint32 rootSlot)
{
    for (QSGNode *child = node->firstChild(); child; child = child->nextSibling()) {
        if (child->isSubtreeBlocked())
            continue;
        if (child->type() == QSGNode::TransformNodeType && m_nodeToRootSlot.contains(child))
            continue;
        if (child->type() == QSGNode::GeometryNodeType) {
            QSGGeometryNode *gn = static_cast<QSGGeometryNode *>(child);
            if (const auto it = m_nodeToPrim.constFind(gn); it != m_nodeToPrim.constEnd()) {
                const NodeStateRecord &state = m_states[it.value().stateIndex];
                if (state.rootIndex == rootSlot)
                    refreshScaleDependentPrims(gn, it.value(), xformMatrix(state.xform));
            }
        }
        refreshScaleDependentPrimsBelow(child, rootSlot);
    }
}

bool Renderer::patchStateSubtree(QSGNode *node, const QMatrix4x4 &local, float opacity)
{
    if (node->isSubtreeBlocked())
        return true;

    const QMatrix4x4 *childLocal = &local;
    QMatrix4x4 combined;

    switch (node->type()) {
    case QSGNode::TransformNodeType: {
        QSGTransformNode *t = static_cast<QSGTransformNode *>(node);
        if (const quint32 slot = m_nodeToRootSlot.value(t, 0)) {
            patchRootMatrix(slot, local * t->matrix());
            childLocal = &combined;
        } else if (!t->matrix().isIdentity()) {
            combined = local * t->matrix();
            childLocal = &combined;
        }
        break;
    }
    case QSGNode::OpacityNodeType:
        opacity *= static_cast<QSGOpacityNode *>(node)->opacity();
        break;
    case QSGNode::ClipNodeType: {
        const auto it = m_clipNodeToIndex.constFind(node);
        if (it == m_clipNodeToIndex.constEnd())
            return false;
        patchClip(it.value(), local);
        break;
    }
    case QSGNode::RenderNodeType:
        if (const auto it = m_nodeToSlow.constFind(node); it != m_nodeToSlow.cend()) {
            SlowElement &e = m_slowElems[it.value()];
            NodeStateRecord &state = m_states[e.stateIndex];
            memcpy(state.xform, local.constData(), 16 * sizeof(float));
            state.opacity = opacity;
            e.needsPrepare = true;
        }
        break;
    case QSGNode::GeometryNodeType: {
        QSGGeometryNode *gn = static_cast<QSGGeometryNode *>(node);
        if (const auto it = m_nodeToPrim.constFind(gn); it != m_nodeToPrim.cend()) {
            const PrimSpan span = it.value();
            NodeStateRecord &state = m_states[span.stateIndex];
            const float effective = span.primCount == 1
                    && m_arenaRefs[span.firstPrim].topology == ArenaTopology::None
                    ? quadOpacity(gn, m_prims[span.firstPrim].kindTex, opacity) : opacity;
            const bool opaque = effective > 0.999f;
            if (opaque != (state.opacity > 0.999f)) {
                for (quint32 p = span.firstPrim; p < span.firstPrim + span.primCount; ++p) {
                    const auto kindTex = m_prims[p].kindTex;
                    if (!(kindTex & BaseOpaqueBit))
                        continue;
                    if (opacity < 0.001f || m_primSlow[p] != SlowNone
                            || m_arenaRefs[p].topology != ArenaTopology::None
                            || (span.primCount != 1 && !m_primIsCore[p])
                            || !isSimpleQuadMaterial(kindTex))
                        return false;
                    m_primIsOpaque[p] = opaque;
                    m_drawListUploadPending = true;
                }
            }
            if (const auto slow = m_primSlow[span.firstPrim]; slow != SlowNone)
                m_slowElems[slow].needsPrepare = true;
            if (m_vertexClipping && state.clipIndex != ClipNone && !m_runClipsStale
                    && clipMappingChanged(state.xform, local))
                m_runClipsStale = true;
            const bool scaleChanged = stateChangeAffectsScale(
                    m_prims[span.firstPrim].kindTex & 0xffu, state.xform, local);
            memcpy(state.xform, local.constData(), 16 * sizeof(float));
            state.opacity = effective;
            m_dirtyStates.add(span.stateIndex);
            if (scaleChanged)
                refreshScaleDependentPrims(gn, span, local);
        } else if (opacity >= 0.001f && m_opacityCulledNodes.contains(gn)) {
            return false;
        }
        break;
    }
    default:
        break;
    }

    for (QSGNode *child = node->firstChild(); child; child = child->nextSibling()) {
        if (!patchStateSubtree(child, *childLocal, opacity))
            return false;
    }
    return true;
}

bool Renderer::patchGeometryNode(QSGGeometryNode *gn, QRhiResourceUpdateBatch *rub)
{
    const auto it = m_nodeToPrim.constFind(gn);
    if (it == m_nodeToPrim.constEnd()) {
        return (m_slowElems.empty() && (!gn->geometry() || !gn->geometry()->vertexCount()))
                || nodeUpdater()->isNodeBlocked(gn, rootNode());
    }

    const PrimSpan span = it.value();
    NodeStateRecord &state = m_states[span.stateIndex];
    const quint32 first = span.firstPrim;
    const auto *g = gn->geometry();
    if (!g || (!g->vertexCount() && m_primSlow[first] == SlowNone))
        return false;
    const quint32 oldKindTex = m_prims[first].kindTex;
    const bool flatQuad = span.primCount == 1 && (oldKindTex & 0xffu) == quint32(MaterialKind::FlatColor)
            && m_primSlow[first] == SlowNone && m_arenaRefs[first].topology == ArenaTopology::None;
    if (flatQuad && !m_primIsCore[first]
            && patchPlainRect(*gn, m_prims[first], m_dirtyPrims, first)) {
        if (oldKindTex != m_prims[first].kindTex && state.opacity > 0.999f) {
            m_primIsOpaque[first] = bool(m_prims[first].kindTex & BaseOpaqueBit);
            m_drawListUploadPending = true;
        }
        return true;
    }

    if (m_primSlow[first] != SlowNone) {
        SlowElement &e = m_slowElems[m_primSlow[first]];
        if (!e.node || !e.vbCapacity)
            return false;
        if (!g->vertexCount()) {
            e.indexCount = e.vertexCount = 0;
            return true;
        }
        if (e.vertexCount == 4 && g->vertexCount() == 4
                && typeid(*gn) == typeid(QSGDefaultInternalRectangleNode)
                && (state.clipIndex == ClipNone || !m_clipChainHasNonRect[state.clipIndex])
                && !static_cast<QSGDefaultInternalRectangleNode *>(gn)->hasGradient()) {
            QVarLengthArray<BuiltPrim, 16> quads;
            const QMatrix4x4 abs = m_roots[state.rootIndex].abs * xformMatrix(state.xform);
            if (buildPrimsForNode(gn, abs, rub, &quads) && !quads.isEmpty())
                return false;
        }
        if (!slowTopology(g->drawingMode(), m_rhi) || slowShaderFor(e.node->activeMaterial()) != e.shader)
            return false;
        if (state.clipIndex != ClipNone) {
            const size_t index = m_primSlow[first];
            for (size_t i = index; i < std::min(index + 2, m_slowElems.size()); ++i) {
                const auto &draw = m_slowElems[i];
                if (!draw.node || !draw.node->activeMaterial())
                    continue;
                quint32 flags = clipDepthFlags(draw.node->activeMaterial());
                if (i) {
                    const auto &prev = m_slowElems[i - 1];
                    const quint32 inherited = m_states[prev.stateIndex].flags;
                    if (flags != inherited && prev.primIndex + 1 == draw.primIndex
                            && sameColorGroup(prev.node, draw.node))
                        flags = inherited;
                }
                if (flags != m_states[draw.stateIndex].flags)
                    return false;
            }
        }
        const quint32 vbytes = quint32(g->vertexCount()) * quint32(g->sizeOfVertex());
        if (vbytes > e.vbCapacity)
            return false;
        e.vertexCount = quint32(g->vertexCount());
        if (!writeSlowIndices(*g, m_rhi, e, m_slowIndexData, e.ibOffset, &m_dirtySlowIndices, e.ibCapacity))
            return false;
        patchBytes(m_slowVertexData, m_dirtySlowVerts, e.vbOffset, g->vertexData(), vbytes);
        e.needsPrepare = true;
        return true;
    }

    const QMatrix4x4 abs = m_roots[state.rootIndex].abs * xformMatrix(state.xform);

    const size_t gradientMark = m_gradientStopData.size();
    const DirtyRange gradientDirtyBefore = m_dirtyGradientWords;
    auto gradientWasteOnFailure = qScopeGuard([this, gradientMark] {
        m_gradientWasteWords += m_gradientStopData.size() - gradientMark;
    });

    QVarLengthArray<BuiltPrim, 16> built;
    if (requiresMaterialShader(*gn, !m_subpixelTextSupported) || !buildPrimsForNode(gn, abs, rub, &built))
        return false;
    if (quint32(built.size()) > span.capacity) {
        m_slackNodes.insert(gn);
        qCDebug(lcGpuRenderer, "patch fail %p: prim count %d -> %d (capacity %d)",
                (void *) gn, int(span.primCount), int(built.size()), int(span.capacity));
        return false;
    }

    float inherited = state.opacity;
    if (flatQuad && !(oldKindTex & BaseOpaqueBit) && (m_prims[first].color >> 24) == 255) {
        QVarLengthArray<qreal, 8> opacities;
        for (auto *n = gn->parent(); n && n != rootNode(); n = n->parent()) {
            if (n->type() == QSGNode::OpacityNodeType)
                opacities.append(static_cast<QSGOpacityNode *>(n)->opacity());
        }
        inherited = 1;
        for (const auto value : std::views::reverse(opacities))
            inherited *= value;
    }
    const float opacity = applyFlatColor(gn, built, inherited);
    DirtyRange gradientInPlace{ 1024 };
    size_t droppedNewStopWords = 0;
    bool keepsNewStops = false;
    for (quint32 i = 0; i < quint32(built.size()); ++i) {
        const quint32 p = span.firstPrim + i;
        const BuiltPrim &bp = built[i];
        const quint32 subpixelKind = quint32(MaterialKind::SdfTextSubpixel);
        if ((bp.prim.kindTex == subpixelKind) != ((m_prims[p].kindTex & 0xffu) == subpixelKind))
            return false;
        const TexRef &old = m_primTex[p];
        if (bp.tex.source != old.source || bp.tex.sampler != old.sampler
                || bool(bp.tex.texture) != bool(old.texture))
            return false;
        if (bp.tex.texture) {
            if (m_primSet[p] == AnySet)
                return false;
            const auto &set = m_textureSets[m_primSet[p]];
            const TexRef &bound = set.entries[textureSlotIndex(m_prims[p], bool(set.page))];
            if (bound.textureId != bp.tex.textureId) {
                if (!set.page && !bp.tex.glyphCache && std::ranges::any_of(m_textureSets, [&](const TextureSet &ts) {
                        return std::ranges::any_of(ts.entries, [&](const TexRef &entry) {
                            return !entry.source && entry.textureId == bound.textureId;
                        });
                    }))
                    return false;
                if (!bp.tex.source || bound.source != bp.tex.source) {
                    m_needsFullRebuild = true;
                    return false;
                }
                retargetTextureEntries(bp.tex.source, bp.tex.texture);
            }
            m_primTex[p] = bp.tex;
        }
        if (bp.promotedCore != bool(m_primIsCore[p]))
            return false;
        const bool opaque = bp.baseOpaque && opacity > 0.999f;
        if (opaque != bool(m_primIsOpaque[p])) {
            if (!flatQuad || built.size() != 1 || bp.promotedCore
                    || bp.prim.kindTex != quint32(MaterialKind::FlatColor)
                    || bp.arenaTopology != ArenaTopology::None)
                return false;
            m_primIsOpaque[p] = opaque;
            m_drawListUploadPending = true;
        }
        const ArenaRef &ref = m_arenaRefs[p];
        if (bp.arenaTopology != ref.topology
                || bp.arenaVertexCount != ref.vertexCount
                || bp.arenaIndexCount != ref.indexCount) {
            return false;
        }

        if (bp.arenaTopology != ArenaTopology::None) {
            if (bp.arenaFamily != ref.family)
                return false;
            writeArena<ArenaWrite::Update>(bp, ref, m_arenaVertexData, m_arenaIndexData,
                                           m_dirtyArenaVerts, m_dirtyArenaIndices);
        }

        PrimRecord &prim = m_prims[p];
        PrimRecord updated = bp.prim;
        const size_t oldStopWords = prim.gradientStopWords();
        const size_t newStopWords = updated.gradientStopWords();
        if (newStopWords > 0 && newStopWords == oldStopWords) {
            const quint32 oldFirst = (gradientRef(prim) >> 9) * 4;
            const quint32 newRef = gradientRef(updated);
            const quint32 newFirst = (newRef >> 9) * 4;
            quint32 *dst = m_gradientStopData.data() + oldFirst;
            const quint32 *src = m_gradientStopData.data() + newFirst;
            if (memcmp(dst, src, newStopWords * 4) != 0) {
                memcpy(dst, src, newStopWords * 4);
                gradientInPlace.add(oldFirst, oldFirst + quint32(newStopWords) - 1);
            }
            updated.extra[3] = std::bit_cast<float>(((oldFirst / 4) << 9) | (newRef & 0x1ffu));
            droppedNewStopWords += newStopWords;
        } else {
            m_gradientWasteWords += oldStopWords;
            keepsNewStops |= newStopWords > 0;
        }

        const quint32 slotBits = prim.kindTex & ~(0xffu | BaseOpaqueBit);
#if defined(Q_OS_WIN)
        if (m_vertexClipping && state.clipIndex != ClipNone && samplesNearest(bp.tex.sampler))
            m_runClipsStale = true;
#endif
        const float z = prim.z;
        if ((prim.kindTex & 0xffu) != (updated.kindTex & 0xffu))
            m_runClipsStale = true;
        prim = updated;
        prim.stateIndex = span.stateIndex;
        prim.kindTex = (prim.kindTex & 0xffu) | slotBits | (bp.baseOpaque ? BaseOpaqueBit : 0);
        prim.z = z;
        m_dirtyPrims.add(p);
    }

    for (quint32 i = quint32(built.size()); i < span.primCount; ++i) {
        const quint32 p = span.firstPrim + i;
        PrimRecord &prim = m_prims[p];
        prim.rect[0] = prim.rect[1] = prim.rect[2] = prim.rect[3] = 0.0f;
        prim.color = 0;
        m_dirtyPrims.add(p);
    }
    if (quint32(built.size()) != span.primCount) {
        PrimSpan updated = span;
        updated.primCount = quint32(built.size());
        m_nodeToPrim.insert(gn, updated);
    }

    if (state.opacity != opacity) {
        state.opacity = opacity;
        m_dirtyStates.add(span.stateIndex);
    }
    gradientWasteOnFailure.dismiss();
    if (keepsNewStops) {
        m_gradientWasteWords += droppedNewStopWords;
    } else if (m_gradientStopData.size() != gradientMark) {
        m_gradientStopData.resize(gradientMark);
        m_dirtyGradientWords = gradientDirtyBefore;
    }
    gradientInPlace.forEachRange([this](quint32 first, quint32 last) {
        m_dirtyGradientWords.add(first, last);
    });
    return true;
}

bool Renderer::patchFlatQuadTransform(QSGTransformNode *transform, const QMatrix4x4 &parentMatrix,
                                      float opacity)
{
    QSGGeometryNode *leaf = soleGeometryLeaf(transform);
    if (!leaf)
        return false;

    const auto it = m_nodeToPrim.constFind(leaf);
    if (it == m_nodeToPrim.cend() || it->primCount != 1
            || (m_prims[it->firstPrim].kindTex & 0xffu) != quint32(MaterialKind::FlatColor)
            || m_arenaRefs[it->firstPrim].topology != ArenaTopology::None)
        return false;

    NodeStateRecord &state = m_states[it->stateIndex];
    if (state.clipIndex != ClipNone
            || state.opacity != quadOpacity(leaf, m_prims[it->firstPrim].kindTex, opacity))
        return false;

    const QMatrix4x4 matrix = parentMatrix * transform->matrix();
    memcpy(state.xform, matrix.constData(), sizeof(state.xform));
    m_dirtyStates.add(it->stateIndex);
    return true;
}

void Renderer::applyIncrementalUpdates(QRhiResourceUpdateBatch *rub)
{
    bool needsWalk = false;
    std::erase_if(m_dirtyStateRoots, [this, rub, &needsWalk](QSGNode *node) {
        if (!isInternalRect(*node))
            return false;
        auto *rect = static_cast<QSGDefaultInternalRectangleNode *>(node);
        if (m_dirtyPrimNodes.contains(rect))
            return true;
        if (!needsWalk && !rect->hasGradient()) {
            if (patchGeometryNode(rect, rub))
                return true;
            needsWalk = true;
        }
        m_dirtyPrimNodes.insert(rect);
        return true;
    });
    if (needsWalk)
        return structuralUpdateScene(rub);

    for (QSGGeometryNode *gn : std::as_const(m_dirtyPrimNodes)) {
        if (!patchGeometryNode(gn, rub)) {
            qCDebug(lcGpuRenderer, "in-loop structural update: geometry patch failed for %p",
                    static_cast<void *>(gn));
            return structuralUpdateScene(rub);
        }
    }

    struct Inherited {
        QMatrix4x4 local;
        float opacity;
        bool reachable;
    };
    QSGNode *lastParent = nullptr;
    Inherited last{};
    QHash<QSGNode *, Inherited> otherParents;
    const auto fallBack = [this, rub] {
        discardStatePatches();
        structuralUpdateScene(rub);
    };

    for (QSGNode *node : std::as_const(m_dirtyStateRoots)) {
        if (node->type() == QSGNode::ClipNodeType) {
            const auto *clip = static_cast<const QSGClipNode *>(node);
            const quint32 i = m_clipNodeToIndex.value(clip, ClipNone);
            if (i < m_resolvedClips.size() && m_clips[i].rectangular && clip->isRectangular()
                    && m_resolvedClips[i].kind == 0) {
                patchClip(i, m_clips[i].local);
                continue;
            }
            return fallBack();
        }
        QSGNode *parent = node->parent();
        if (!parent)
            continue;
        if (parent != lastParent) {
            if (lastParent)
                otherParents.insert(lastParent, last);
            if (const auto it = otherParents.constFind(parent); it != otherParents.cend()) {
                last = it.value();
            } else {
                quint32 rootSlot;
                last.reachable = computeInheritedState(parent, &rootSlot, &last.local, &last.opacity);
            }
            lastParent = parent;
        }
        if (!last.reachable)
            continue;

        if (node->type() == QSGNode::TransformNodeType) {
            auto *transform = static_cast<QSGTransformNode *>(node);
            if (const quint32 slot = m_nodeToRootSlot.value(transform, 0)) {
                patchRootMatrix(slot, last.local * transform->matrix());
                continue;
            }
            if (patchFlatQuadTransform(transform, last.local, last.opacity))
                continue;
        }

        if (!patchStateSubtree(node, last.local, last.opacity)) {
            qCDebug(lcGpuRenderer, "state patch failed for node %p type %d; structural update",
                    (void *) node, int(node->type()));
            return fallBack();
        }
    }

    if (!finishStatePatches()) {
        qCDebug(lcGpuRenderer, "clip resolution after state patches failed; structural update");
        return fallBack();
    }

    if (m_drawListUploadPending)
        buildDrawList();
    clearAll(m_dirtyStateRoots, m_dirtyPrimNodes);
}

static QRhiComputePipeline *createCullPipeline(QRhi *rhi, QRhiShaderResourceBindings *srb,
                                                const QShader &shader)
{
    if (!shader.isValid())
        return nullptr;
    auto pipeline = std::unique_ptr<QRhiComputePipeline>(rhi->newComputePipeline());
    pipeline->setShaderStage({ QRhiShaderStage::Compute, shader });
    pipeline->setShaderResourceBindings(srb);
    return pipeline->create() ? pipeline.release() : nullptr;
}

static void ensureBindlessCullPipeline(SharedState *shared)
{
    if (!shared->bindlessLayout || shared->bindlessCullAttempted)
        return;
    shared->bindlessCullAttempted = true;
    if (shared->rhi->resourceLimit(QRhi::MaxBindlessResourceArrays) < 7
            || shared->rhi->resourceLimit(QRhi::MaxBindlessStorageBuffers) < 9)
        return;

    std::unique_ptr<QRhiShaderResourceBindings> table(shared->rhi->newShaderResourceBindings());
    const auto stage = Binding::ComputeStage;
    table->setBindings({
        Binding::resourceArray(0, stage, Binding::UniformBuffer, 1),
        Binding::resourceArray(1, stage, Binding::BufferLoad, 1),
        Binding::resourceArray(2, stage, Binding::BufferLoad, 1),
        Binding::resourceArray(3, stage, Binding::BufferLoad, 1),
        Binding::resourceArray(4, stage, Binding::BufferLoad, 1),
        Binding::resourceArray(5, stage, Binding::BufferLoadStore, 4),
        Binding::resourceArray(6, stage, Binding::BufferLoad, 1)
    });
    if (!table->create())
        return;

    const auto cs = QSGMaterialShaderPrivate::loadShader(
            ":/qt-project.org/scenegraph/shaders_ng/gpu/cull_bindless.comp.qsb"_L1);
    if (auto *pipeline = createCullPipeline(shared->rhi, table.get(), cs)) {
        shared->bindlessCullPipeline = pipeline;
        shared->cullTable = table.release();
    }
}

bool Renderer::ensureResources(QRhiResourceUpdateBatch *rub)
{
#if defined(Q_OS_ANDROID) && QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
    if (m_fullUploadPending && m_vertexClipping && !m_shared->bindlessLayout
            && m_rhi->backend() == QRhi::Vulkan && startupProgram.exists())
        (*startupProgram)->seed(m_rhi, rub);
#endif
    const bool gles = usesGlesRecords(m_rhi, m_orderBuf);
    struct {
        float projection[16];
        float pixelSize[2];
        float deviceSize[2];
    } viewData;
    memcpy(viewData.projection, projectionMatrix(0).constData(), 16 * sizeof(float));
    const QRect vpr = viewportRect();
    viewData.pixelSize[0] = vpr.width() > 0 ? 2.0f / float(vpr.width()) : 0.0f;
    viewData.pixelSize[1] = vpr.height() > 0 ? 2.0f / float(vpr.height()) : 0.0f;
    viewData.deviceSize[0] = float(deviceRect().width());
    viewData.deviceSize[1] = float(deviceRect().height());
    static_assert(sizeof(viewData) == sizeof(m_viewDataCache));
    const bool viewDataChanged = !m_viewDataCacheValid
            || memcmp(&viewData, m_viewDataCache, sizeof(viewData)) != 0;
    auto *records = gles ? &glesRecords[this] : nullptr;
    if (!m_clips.empty()) {
        auto &origin = records ? records->clipOrigin : deferredQuadPipelines[this].clipOrigin;
        const auto current = deviceViewport(*this).topLeft();
        const bool moved = std::exchange(origin, current) != current;
        if ((viewDataChanged || moved) && !m_clipsNeedResolveUpload) {
            if (!resolveClips())
                return false;
            m_runClipsStale = true;
        }
    }
    if (m_runClipsStale)
        classifyRunClips();

    using CullRun = std::array<quint32, 4>;
    QVarLengthArray<CullRun, 64> runTable;
    if (m_cullEnabled && (m_fullUploadPending || m_drawListUploadPending)) {
        quint32 quads = 0;
        quint32 groups = 0;
        bool shouldCull = m_order.size() >= m_cullThreshold;
#if defined(Q_OS_ANDROID)
        if (shouldCull && m_rhi->backend() == QRhi::Vulkan)
            shouldCull = deferredQuadPipelines[this].scissors.empty();
#endif
        if (shouldCull) {
            runTable.reserve(qsizetype(m_runs.size()));
            for (const Run &run : m_runs) {
                const quint32 count = run.slow || run.arenaTopology != ArenaTopology::None ? 0 : run.count;
                const quint32 chunks = count / 256 + (count % 256 != 0);
                runTable.append(CullRun{ run.base, run.count, chunks, groups });
                quads += count;
                groups += chunks;
            }
        }
        const bool active = groups && quads >= m_cullThreshold
                && std::cmp_less_equal(groups, m_rhi->resourceLimit(QRhi::MaxThreadGroupsPerDimension));
        if (std::exchange(m_cullActive, active) != active) {
            if (m_shared->cullTableOwner == this)
                m_shared->cullTableOwner = nullptr;
            m_textureSetSrbsDirty = true;
        }
        m_hasCullableRuns = active;
        m_cullChunkCount = active ? groups : 0;
    }

    const quint64 orderBytes = quint64(m_order.size()) * sizeof(quint32);
    const quint64 orderBufferBytes = m_shared->bindlessLayout ? ((orderBytes + 15) & ~quint64(15)) : orderBytes;
    auto resetOnFailure = qScopeGuard([this, gles] {
        const bool retried = rendererData(this, gles).retryRequested;
        releaseCachedResources();
        if (retried)
            rendererData(this, gles).retryRequested = true;
    });
    bool srbInvalid = false;
    const auto ensureUniform = [&](QRhiBuffer *&buf, bool isStatic) {
        return ensureBufferCapacity(m_rhi, buf, isStatic ? QRhiBuffer::Static : QRhiBuffer::Dynamic,
                                    QRhiBuffer::UniformBuffer, sizeof(viewData), srbInvalid);
    };
    const auto writeUniform = [rub](QRhiBuffer *buf, bool isStatic, const auto &data) {
        static_assert(sizeof(data) == sizeof(viewData));
        if (isStatic)
            rub->uploadStaticBuffer(buf, 0, sizeof(data), &data);
        else
            rub->updateDynamicBuffer(buf, 0, sizeof(data), &data);
    };
    const auto ensureData = [&]<typename T>(T &resource, DirtyRange &dirty, quint64 count, quint32 stride,
                                             QRhiBuffer::UsageFlag usage = QRhiBuffer::StorageBuffer) {
        bool changed = false;
        if constexpr (std::same_as<T, QRhiBuffer *>) {
            if (!count && usage != QRhiBuffer::StorageBuffer)
                return true;
            if (!ensureBufferCapacity(m_rhi, resource, QRhiBuffer::Static, usage, count * stride, changed))
                return false;
        } else if (!ensureRecordTexture(m_rhi, resource, count, stride, changed)) {
            return false;
        }
        srbInvalid |= changed && usage == QRhiBuffer::StorageBuffer;
        if (changed && count)
            dirty.add(0, quint32(count - 1));
        return true;
    };
    if (!ensureData(m_primBuf, m_dirtyPrims, m_prims.size(), sizeof(PrimRecord))
            || !ensureData(m_stateBuf, m_dirtyStates, m_states.size(), sizeof(NodeStateRecord))
            || !ensureBufferCapacity(m_rhi, m_orderBuf, QRhiBuffer::Static,
                                     gles ? QRhiBuffer::VertexBuffer : QRhiBuffer::StorageBuffer,
                                     orderBufferBytes, gles ? m_drawListUploadPending : srbInvalid)
            || !ensureData(m_gradientBuf, m_dirtyGradientWords, qMax<size_t>(2, m_gradientStopData.size()), 4)) {
        return false;
    }
    if (records) {
        if (!ensureData(records->prims, m_dirtyPrims, m_prims.size(), sizeof(PrimRecord))
                || !ensureData(records->states, m_dirtyStates, m_states.size(), sizeof(NodeStateRecord))
                || !ensureData(records->roots, m_dirtyRoots, m_roots.size(), 16 * sizeof(float))) {
            return false;
        }
        if (!records->sampler) {
            auto sampler = std::unique_ptr<QRhiSampler>(m_rhi->newSampler(
                    QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
                    QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
            if (!sampler->create())
                return false;
            records->sampler = std::move(sampler);
            srbInvalid = true;
        }
    }
    const auto disableCulling = [this] {
        if (m_shared->cullTableOwner == this)
            m_shared->cullTableOwner = nullptr;
        m_cullEnabled = m_cullActive = m_hasCullableRuns = false;
        m_textureSetSrbsDirty = true;
    };
    if (m_cullActive) {
        ensureBindlessCullPipeline(m_shared);
        const auto storage = [&](QRhiBuffer *&buf, quint64 bytes, QRhiBuffer::UsageFlags extra = {}) {
            return ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static,
                                         QRhiBuffer::StorageBuffer | extra, bytes, srbInvalid);
        };
        if (!storage(m_culledOrderBuf, orderBufferBytes)
                || !storage(m_indirectBuf, quint64(m_runs.size()) * sizeof(QRhiIndirectDrawCommand),
                            QRhiBuffer::IndirectBuffer)
                || !storage(m_cullRunBuf, quint64(m_runs.size()) * sizeof(CullRun))
                || !ensureUniform(m_cullUbuf, m_shared->cullTable)
                || !storage(m_cullScratchBuf, orderBytes)
                || !storage(m_cullChunkBuf, quint64(m_cullChunkCount) * sizeof(quint32))) {
            disableCulling();
        }
    }
    const size_t slowVertexBytes = qMax(m_slowVertexData.size(), size_t(!m_slowElems.empty()));
    bool instanceBufferChanged = false;
    if (!ensureData(m_clipBuf, m_dirtyClips, m_resolvedClips.size(), sizeof(ResolvedClip))
            || (!gles && !ensureData(m_rootBuf, m_dirtyRoots, m_roots.size(), 16 * sizeof(float)))
            || !ensureUniform(m_viewUbuf, m_shared->bindlessLayout)
            || (!m_arenaIndirectData.empty()
                && !ensureBufferCapacity(m_rhi, m_arenaIndirectBuf, QRhiBuffer::Static, QRhiBuffer::IndirectBuffer,
                                         m_arenaIndirectData.size(), m_drawListUploadPending))
            || !ensureData(m_arenaVbuf, m_dirtyArenaVerts, m_arenaVertexData.size(), 1, QRhiBuffer::VertexBuffer)
            || !ensureData(m_arenaIbuf, m_dirtyArenaIndices, m_arenaIndexData.size(), 1, QRhiBuffer::IndexBuffer)
            || !ensureData(m_slowVbuf, m_dirtySlowVerts, slowVertexBytes, 1, QRhiBuffer::VertexBuffer)
            || !ensureData(m_slowIbuf, m_dirtySlowIndices, m_slowIndexData.size(), 1, QRhiBuffer::IndexBuffer)
            || (!m_arenaVertexData.empty()
                && !ensureBufferCapacity(m_rhi, m_arenaInstanceBuf, QRhiBuffer::Static, QRhiBuffer::VertexBuffer,
                                         quint64(m_prims.size()) * sizeof(quint32), instanceBufferChanged))) {
        return false;
    }
    std::unique_ptr<QRhiTexture> newDummyTexture;
    if (!m_shared->dummyTexture) {
        newDummyTexture.reset(m_rhi->newTexture(QRhiTexture::RGBA8, QSize(1, 1)));
        if (!newDummyTexture || !newDummyTexture->create()) {
            qCWarning(lcGpuRenderer, "Failed to create the GPU renderer's dummy texture");
            return false;
        }
    }
    resetOnFailure.dismiss();
    if (instanceBufferChanged) {
        QVarLengthArray<quint32, 64> ids(m_arenaInstanceBuf->size() / sizeof(quint32));
        std::ranges::iota(ids, quint32{0});
        rub->uploadStaticBuffer(m_arenaInstanceBuf, 0, quint32(ids.size()) * sizeof(quint32), ids.constData());
    }
    if (newDummyTexture) {
        constexpr quint32 transparent = 0;
        rub->uploadTexture(newDummyTexture.get(),
                           QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(&transparent, sizeof(transparent))));
        m_shared->dummyTexture = newDummyTexture.release();
    }

    if (QRhiResourceUpdateBatch *glyphBatch = m_context->maybeGlyphCacheResourceUpdates()) {
        rub->merge(glyphBatch);
        m_context->resetGlyphCacheResources();
    }

    const auto upload = [rub, full = m_fullUploadPending]<typename T>(
            QRhiBuffer *buf, const std::vector<T> &data, DirtyRange &dirty,
            quint32 width = 1, bool forceFull = false) {
        if (data.empty())
            return;
        if (full || forceFull) {
            rub->uploadStaticBuffer(buf, 0, quint32(data.size() * sizeof(T)), data.data());
        } else if (dirty.isValid()) {
            const quint32 stride = width * sizeof(T);
            dirty.forEachRange([&](quint32 first, quint32 last) {
                rub->uploadStaticBuffer(buf, first * stride, (last - first + 1) * stride,
                                        data.data() + size_t(first) * width);
            }, quint32(data.size() / width - 1));
        }
    };
    upload(m_gradientBuf, m_gradientStopData, m_dirtyGradientWords);

    const bool uploadDrawList = m_fullUploadPending || m_drawListUploadPending;
    m_arenaIcbsStale |= uploadDrawList;
#if defined(Q_OS_ANDROID)
    RendererData *quad = records;
    if (!quad && m_rhi->backend() == QRhi::Vulkan && !m_tiledEnabled && !m_shared->bindlessLayout)
        quad = &deferredQuadPipelines[this];

    std::span<OpaqueInterior> interiors;
    if (quad) {
        auto &blocks = quad->blocks;
        auto &hidden = quad->hidden;
        const bool reset = uploadDrawList || m_dirtyPrims.isValid() || m_dirtyStates.isValid()
                || m_dirtySlowVerts.isValid();
        if (reset)
            clearAll(blocks, hidden);
        const bool scan = reset ? m_fullUploadPending && m_slowElems.size() >= QuadBlock::MinQuads
                                : m_dirtyRoots.isValid();
        if (scan && !m_cullActive && m_order.size() >= QuadBlock::MinQuads) {
            QuadBlock::extend(blocks, m_order.size(), [&](QuadBlock &block, size_t j) {
                const quint32 i = m_order[j];
                if (m_primSlow[i] != SlowNone) {
                    const auto &e = m_slowElems[m_primSlow[i]];
                    const auto &state = m_states[e.stateIndex];
                    if (e.node && isDistanceFieldText(e.node->activeMaterial()))
                        return block.includeGlyphs(state, e.node->geometry(), e.vertexCount, e.vbCapacity);
                    const auto clip = state.clipIndex;
                    if (clip == ClipNone || !e.node || !isInternalRect(*e.node)
                            || m_clipChainHasNonRect[clip])
                        return false;
                    return block.include(m_clips[clip]);
                }
                const quint32 shape = m_primIsCore[i] && i ? i - 1 : i;
                const auto &p = m_prims[shape];
                const auto &state = m_states[p.stateIndex];
                return m_arenaRefs[i].topology == ArenaTopology::None
                        && p.stateIndex == m_prims[i].stateIndex
                        && block.include(state.rootIndex, state.xform, p.rect, p.antialiasingMargin());
            });
        }
        const auto *view = viewData.projection;
        if (blocks.empty() || m_cullActive || !canTrimBlocks(view, vpr, deviceRect())) {
            hidden.clear();
        } else if (hidden.empty() || viewDataChanged || m_dirtyRoots.isValid()) {
            hidden.assign((m_order.size() + QuadBlock::Size - 1) / QuadBlock::Size, 0);
            std::ranges::transform(blocks, hidden.begin(), [&](const QuadBlock &block) {
                return block.outside(m_roots, view);
            });
        }
        auto &cache = quad->interiors;
        if (uploadDrawList) {
            size_t count = 0;
            for (quint32 p : m_paintOrder) {
                if (!p || !m_primIsCore[p])
                    continue;
                if (count == cache.size())
                    cache.push_back({ p });
                else if (cache[count].index != p)
                    cache[count] = { p };
                ++count;
            }
            cache.resize(count);
        }
        interiors = cache;
    }
    if (!interiors.empty() && (uploadDrawList || viewDataChanged
            || m_dirtyPrims.isValid() || m_dirtyStates.isValid() || m_dirtyRoots.isValid()
            || m_clipsNeedResolveUpload || m_dirtyClips.isValid()
            || renderTarget().rt->sampleCount() != m_pipelineSampleCount)) {
        const bool eligible = renderTarget().rt->sampleCount() == 1
                && mapsAabbToAabb(viewData.projection) && viewData.projection[8] == 0
                && viewData.projection[9] == 0 && viewData.pixelSize[0] > 0 && viewData.pixelSize[1] > 0
                && std::abs(viewData.projection[0]) >= viewData.pixelSize[0]
                && std::abs(viewData.projection[5]) >= viewData.pixelSize[1];
        const bool pixelGrid = eligible && std::abs(viewData.projection[0]) == viewData.pixelSize[0]
                && std::abs(viewData.projection[5]) == viewData.pixelSize[1]
                && std::abs(viewData.projection[12]) == 1 && std::abs(viewData.projection[13]) == 1;
        if (!quad->maliG72)
            quad->maliG72 = m_rhi->driverInfo().deviceName.contains(MaliG72::DeviceName);
        for (auto &entry : interiors) {
            const auto &core = m_prims[entry.index];
            const auto &shape = m_prims[entry.index - 1];
            const auto &state = m_states[core.stateIndex];
            const bool simpleClip = state.clipIndex == ClipNone || !m_clipChainHasNonAabb[state.clipIndex];
            const auto &root = m_roots[state.rootIndex].abs;
            const float margin = shape.extra[0] + 0.75f;
            const int a = eligible && simpleClip ? interiorAxis(shape, core, state, root, margin) : -1;
            bool aligned = false;
            if (a >= 0 && pixelGrid && (entry.pixelAligned || uploadDrawList) && shape.extra[0] == 0) {
                const auto integral = [](float x) { return std::abs(x) <= 0x1p20f && x == std::trunc(x); };
                aligned = integral(root.constData()[12 + a]) && integral(state.xform[12 + a])
                        && integral(shape.rect[a]) && integral(shape.rect[a + 2]);
            }
            const float inset = aligned ? 0 : margin;
            OpaqueInterior next{ entry.index, qint8(a), aligned, a >= 0 ? shape.rect[a] + inset : 0,
                                 a >= 0 ? shape.rect[a + 2] - 2 * inset : 0 };
            if (*quad->maliG72 && pixelGrid && a == 1 && shape.extra[0] == 0 && shape.extra[2] == 1
                    && shape.rect[3] <= MaliG72::MaxHeight) {
                const float width = shape.rect[2];
                if (width >= MaliG72::MinWidth && width < MaliG72::Inset.size()
                        && width == std::trunc(width))
                    next.marginScale = float(MaliG72::Padding)
                            / (MaliG72::Padding - MaliG72::Inset[int(width)]);
            }
            if (entry != next) {
                if (entry.marginScale != next.marginScale || (entry.axis == -2 && *quad->maliG72))
                    m_dirtyPrims.add(entry.index - 1);
                entry = next;
                m_dirtyPrims.add(entry.index);
            }
        }
    }
    if (!m_fullUploadPending && !m_dirtyPrims.isValid())
        interiors = {};
#endif
    {
#if defined(Q_OS_ANDROID)
        const auto restoreInteriors = applyInteriors(m_prims, interiors);
#endif
        if (records) {
            if (records->sceneIsBasic || records->sceneIsCompact)
                records->storageStale |= m_fullUploadPending || m_dirtyPrims.isValid() || m_dirtyStates.isValid();
            uploadRecordChanges(rub, records->prims.get(), records->storageStale ? nullptr : m_primBuf,
                                std::as_bytes(std::span(m_prims)), sizeof(PrimRecord), m_dirtyPrims, m_fullUploadPending);
            const bool maskClips = records->sceneIsCompact && records->usesScissor;
            const bool maskChanged = std::exchange(records->clipIndicesMasked, maskClips) != maskClips;
            records->storageStale |= maskClips;
            uploadRecordChanges(rub, records->states.get(), records->storageStale ? nullptr : m_stateBuf,
                                std::as_bytes(std::span(m_states)), sizeof(NodeStateRecord), m_dirtyStates,
                                m_fullUploadPending || maskChanged, maskClips ? &ClipNone : nullptr,
                                records->shaderClipStates);
            uploadRecordChanges(rub, records->roots.get(), nullptr, std::as_bytes(std::span(m_rootMatrixData)),
                                16 * sizeof(float), m_dirtyRoots, m_fullUploadPending);
        } else {
            upload(m_primBuf, m_prims, m_dirtyPrims);
            upload(m_stateBuf, m_states, m_dirtyStates);
        }
    }
    if (uploadDrawList && orderBytes)
        rub->uploadStaticBuffer(m_orderBuf, 0, quint32(orderBytes), m_order.data());
    if (!gles)
        upload(m_rootBuf, m_rootMatrixData, m_dirtyRoots, 16);
    const bool clipsChanged = m_fullUploadPending || m_clipsNeedResolveUpload || m_dirtyClips.isValid();
    if (clipsChanged || viewDataChanged)
        m_stencilChains.clear();
    if (records && (records->clipStorageStale || records->scissorOnly()))
        records->clipStorageStale |= clipsChanged;
#if defined(Q_OS_WIN)
    else if (const auto *mask = clipsChanged && !m_resolvedClips.empty()
                     ? &deferredQuadPipelines[this].fragmentClips : nullptr;
             mask && !mask->isEmpty()) {
        const auto lastClip = quint32(m_resolvedClips.size() - 1);
        if (m_fullUploadPending || m_clipsNeedResolveUpload)
            m_dirtyClips.add(0, lastClip);
        m_dirtyClips.forEachRange([&](quint32 first, quint32 last) {
            constexpr auto stride = sizeof(ResolvedClip);
            QByteArray data((last - first + 1) * stride, Qt::Uninitialized);
            for (quint32 i = first; i <= last; ++i) {
                auto c = m_resolvedClips[i];
                if (mask->testBit(i) && c.kind == 0) {
                    c.inv0[0] = c.inv1[1] = c.inv3[3] = 1;
                    c.kind = 1;
                }
                memcpy(data.data() + (i - first) * stride, &c, stride);
            }
            rub->uploadStaticBuffer(m_clipBuf, first * stride, std::move(data));
        }, lastClip);
    }
#endif
    else if (m_slowElems.size() != m_prims.size())
        upload(m_clipBuf, m_resolvedClips, m_dirtyClips, 1, m_clipsNeedResolveUpload);
    m_clipsNeedResolveUpload = false;
    upload(m_arenaVbuf, m_arenaVertexData, m_dirtyArenaVerts);
    upload(m_arenaIbuf, m_arenaIndexData, m_dirtyArenaIndices);
    upload(m_slowVbuf, m_slowVertexData, m_dirtySlowVerts);
    upload(m_slowIbuf, m_slowIndexData, m_dirtySlowIndices);
    m_fullUploadPending = false;
    m_drawListUploadPending = false;

    if (uploadDrawList && !m_arenaIndirectData.empty())
        rub->uploadStaticBuffer(m_arenaIndirectBuf, 0, quint32(m_arenaIndirectData.size()), m_arenaIndirectData.data());
    if (m_cullActive && !runTable.isEmpty())
        rub->uploadStaticBuffer(m_cullRunBuf, 0, quint32(runTable.size() * sizeof(CullRun)), runTable.constData());
    for (auto *dirty : { &m_dirtyPrims, &m_dirtyStates, &m_dirtyRoots, &m_dirtyClips, &m_dirtyGradientWords,
                         &m_dirtyArenaVerts, &m_dirtyArenaIndices, &m_dirtySlowVerts, &m_dirtySlowIndices })
        dirty->reset();

    if (!m_slowElems.empty()) {
        auto &data = rendererData(this, gles);
        data.uniforms.resizeForOverwrite(qMin(m_slowUbufBytes, RendererData::UniformCacheLimit));
        auto &previous = data.materialView;
        const RendererData::MaterialView current{vpr.topLeft(), deviceRect().topLeft(),
                                                 devicePixelRatio(), invertFrontFace()};
        if (viewDataChanged || previous != current) {
            previous = current;
            markAllSlowElementsDirty();
        }
    }
    const bool viewChanged = srbInvalid || viewDataChanged;
    if (viewChanged) {
        writeUniform(m_viewUbuf, m_shared->bindlessLayout, viewData);
        memcpy(m_viewDataCache, &viewData, sizeof(viewData));
        m_viewDataCacheValid = true;
    }

    if (m_cullActive && (uploadDrawList || viewChanged)) {
        struct {
            float projection[16];
            quint32 runCount;
            quint32 pad[3];
        } cullData{};
        memcpy(cullData.projection, viewData.projection, sizeof(cullData.projection));
        cullData.runCount = quint32(m_runs.size());
        if (m_shared->cullTable && srbInvalid && m_shared->cullTableOwner == this)
            m_shared->cullTableOwner = nullptr;
        writeUniform(m_cullUbuf, m_shared->cullTable, cullData);
    }

    m_tileSrbDirty |= srbInvalid;

    if (m_cullActive && !m_shared->cullTable && (srbInvalid || !m_cullFlagsSrb)) {
        if (!m_cullFlagsSrb) {
            m_cullFlagsSrb = m_rhi->newShaderResourceBindings();
            m_cullScanSrb = m_rhi->newShaderResourceBindings();
            m_cullScatterSrb = m_rhi->newShaderResourceBindings();
        }
        constexpr auto stage = Binding::ComputeStage;
        const auto view = Binding::uniformBuffer(0, stage, m_cullUbuf);
        const auto order = Binding::bufferLoad(4, stage, m_orderBuf);
        const auto runs = Binding::bufferLoad(6, stage, m_cullRunBuf);
        const auto scratch = Binding::bufferLoadStore(8, stage, m_cullScratchBuf);
        const auto chunks = Binding::bufferLoadStore(cullChunkBufferBinding, stage, m_cullChunkBuf);
        m_cullFlagsSrb->setBindings({
            view, Binding::bufferLoad(1, stage, m_primBuf), Binding::bufferLoad(2, stage, m_stateBuf),
            Binding::bufferLoad(3, stage, m_rootBuf), order, runs, scratch, chunks
        });
        m_cullScanSrb->setBindings({ view, runs, Binding::bufferStore(7, stage, m_indirectBuf), chunks });
        m_cullScatterSrb->setBindings({
            view, order, Binding::bufferStore(5, stage, m_culledOrderBuf), runs, scratch, chunks
        });
        if (!m_cullFlagsSrb->create() || !m_cullScanSrb->create()
                || !m_cullScatterSrb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create culling shader resource bindings");
            deleteAndNull(m_cullFlagsSrb, m_cullScanSrb, m_cullScatterSrb);
            disableCulling();
        }
    }

    if (m_cullActive && !m_shared->cullFlagsPipeline && m_cullFlagsSrb) {
        auto &s = *m_shared;
        const auto create = [this](QRhiComputePipeline *&pipeline, QRhiShaderResourceBindings *srb,
                                   QShader &shader, QLatin1StringView path) {
            ensureShader(shader, path);
            pipeline = createCullPipeline(m_rhi, srb, shader);
            return pipeline != nullptr;
        };
        if (!create(s.cullFlagsPipeline, m_cullFlagsSrb, s.cullFlagsCs,
                    ":/qt-project.org/scenegraph/shaders_ng/gpu/cullflags.comp.qsb"_L1)
                || !create(s.cullScanPipeline, m_cullScanSrb, s.cullScanCs,
                           ":/qt-project.org/scenegraph/shaders_ng/gpu/cullscan.comp.qsb"_L1)
                || !create(s.cullScatterPipeline, m_cullScatterSrb, s.cullScatterCs,
                           ":/qt-project.org/scenegraph/shaders_ng/gpu/cullscatter.comp.qsb"_L1)) {
            qCWarning(lcGpuRenderer, "Failed to create culling compute pipelines");
            deleteAndNull(s.cullFlagsPipeline, s.cullScanPipeline, s.cullScatterPipeline);
            disableCulling();
        }
    }
    m_textureSetSrbsDirty |= srbInvalid;
    if (m_textureSetSrbsDirty || m_shared->bindlessLayout) {
        for (TextureSet &set : m_textureSets) {
            if (!updateTextureSet(set, m_textureSetSrbsDirty))
                return false;
        }
        m_srb = m_shared->bindlessLayout ? m_shared->bindlessLayout : m_textureSets[0].srb;
        m_textureSetSrbsDirty = false;
    } else if (viewDataChanged && m_rhi->backend() == QRhi::OpenGLES2) {
        for (const TextureSet &set : m_textureSets)
            set.srb->updateResources(QRhiShaderResourceBindings::BindingsAreSorted);
    }
    return true;
}

static bool updateSceneBuffers(QRhiShaderResourceBindings *srb, int sceneIndex,
                               QRhiBuffer *viewBuffer,
                               const std::array<Binding::BufferBinding, sceneStorageBufferCount> &storage)
{
    const Binding::BufferBinding view { viewBuffer };
    return srb->updateResourceArray(0, sceneIndex, 1, &view)
            && srb->updateResourceArray(2, sceneIndex * sceneStorageBufferCount,
                                        sceneStorageBufferCount, storage.data());
}

void Renderer::releaseTextureSet(TextureSet &set)
{
    if (!set.page)
        return deleteAndNull(set.srb);
    BindlessPage &page = *set.page;
    if (GraphicsTable *table = page.table; table && m_sharedGeneration == m_shared->generation) {
        table->sceneSlots.clearBit(page.sceneIndex);
        const bool empty = !table->sceneSlots.count(true);
        if (empty && table->srb.get() != m_shared->bindlessLayout) {
            m_shared->graphicsTables.removeOne(table);
            delete table;
        } else {
            updateSceneBuffers(table->srb.get(), page.sceneIndex, nullptr, {});
            if (!page.textureRange.isEmpty()) {
                static constexpr std::array<QRhiTexture *, texturesPerPage> emptyTextures{};
                table->srb->updateResourceArray(7, page.textureRange.x(), page.textureRange.width(),
                                                emptyTextures.data());
                table->textureSlots.deallocate(page.textureRange);
            }
            if (empty)
                table->exclusiveOwner = nullptr;
        }
    }
    page.table = nullptr;
    page.sceneIndex = -1;
    page.textureRange = {};
    set.srb = nullptr;
}

bool Renderer::updateBindlessPage(TextureSet &set, bool buffersChanged)
{
    BindlessPage &page = *set.page;
    if (!buffersChanged && page.table && page.dirtySlots.isEmpty()
            && page.table->uploadedSamplers == m_shared->bindlessSamplers.size())
        return true;

    const Renderer *owner = std::ranges::any_of(std::as_const(set.entries), [](const TexRef &entry) {
        return entry.texture && entry.texture->flags().testFlag(QRhiTexture::RenderTarget);
    }) ? this : nullptr;
    const int count = set.entries.size();
    const int previousWidth = page.textureRange.width();
    if (page.table && (page.table->exclusiveOwner != owner || previousWidth < count))
        releaseTextureSet(set);
    const bool assigned = !page.table;
    if (assigned) {
        const int width = count > previousWidth ? qMax(count, qMin(texturesPerPage, previousWidth * 2))
                                                 : count;
        const auto reserve = [&](GraphicsTable *table) {
            const auto used = table->sceneSlots.count(true);
            if (used == table->sceneSlots.size() || (used && table->exclusiveOwner != owner))
                return false;
            if (width) {
                page.textureRange = table->textureSlots.allocate(QSize(width, 1));
                if (page.textureRange.isEmpty() && width > count)
                    page.textureRange = table->textureSlots.allocate(QSize(count, 1));
                if (page.textureRange.isEmpty())
                    return false;
            }
            int index = 0;
            while (table->sceneSlots.testBit(index))
                ++index;
            table->sceneSlots.setBit(index);
            table->exclusiveOwner = owner;
            page.sceneIndex = index;
            page.table = table;
            set.srb = table->srb.get();
            return true;
        };
        for (GraphicsTable *table : std::as_const(m_shared->graphicsTables)) {
            if (reserve(table))
                break;
        }
        if (!page.table) {
            GraphicsTable *table = createGraphicsTable(m_shared);
            if (!table || !reserve(table))
                return false;
        }
    }

    if (assigned || buffersChanged) {
        if (!updateSceneBuffers(set.srb, page.sceneIndex, m_viewUbuf, {{
                { m_primBuf }, { m_stateBuf },
                { m_cullActive ? m_culledOrderBuf : m_orderBuf },
                { m_clipBuf }, { m_rootBuf }, { m_gradientBuf }
        }})) {
            releaseTextureSet(set);
            return false;
        }
    }
    auto retryNewRange = qScopeGuard([&] {
        if (assigned) {
            page.dirtySlots.reserve(count);
            for (int i = 0; i < count; ++i)
                page.dirtySlots.insert(i);
        }
    });
    GraphicsTable &table = *page.table;
    const auto &samplers = m_shared->bindlessSamplers;
    if (table.uploadedSamplers < samplers.size()) {
        const int first = table.uploadedSamplers;
        if (!set.srb->updateResourceArray(9, first, samplers.size() - first,
                                          samplers.constData() + first))
            return false;
        table.uploadedSamplers = samplers.size();
    }

    QVarLengthArray<QRhiTexture *, 32> textures;
    const std::span<const TexRef> entries(set.entries);
    const auto upload = [&](int first, int end) {
        textures.resize(end - first);
        std::ranges::transform(entries.subspan(first, end - first), textures.begin(), &TexRef::texture);
        return set.srb->updateResourceArray(7, page.textureRange.x() + first,
                                            textures.size(), textures.constData());
    };
    if (assigned || page.dirtySlots.size() == count) {
        if (count && !upload(0, count))
            return false;
    } else {
        auto indices = page.dirtySlots.values();
        std::ranges::sort(indices);
        const auto consecutive = [](int a, int b) { return b == a + 1; };
        for (auto slotsRange : indices | std::views::chunk_by(consecutive)) {
            if (!upload(slotsRange.front(), slotsRange.back() + 1))
                return false;
        }
    }
    retryNewRange.dismiss();
    page.dirtySlots.clear();
    return true;
}

bool Renderer::updateTextureSet(TextureSet &set, bool buffersChanged)
{
    if (set.page)
        return updateBindlessPage(set, buffersChanged);

    const bool needsCreate = !set.srb;
    if (!needsCreate && !buffersChanged)
        return true;
    QRhiSampler *dummySampler = fallbackSampler(m_shared);
    if (!dummySampler) {
        qCWarning(lcGpuRenderer, "Failed to create fallback sampler");
        return false;
    }
    if (needsCreate)
        set.srb = m_rhi->newShaderResourceBindings();

    std::array<Binding::TextureAndSampler, shaderTextureCount> texSamplers;
    const auto &entries = std::as_const(set.entries);
    for (qsizetype i = 0; i < std::ssize(texSamplers); ++i) {
        if (i < entries.size() && entries[i].texture)
            texSamplers[i] = { entries[i].texture, entries[i].sampler };
        else
            texSamplers[i] = { m_shared->dummyTexture, dummySampler };
    }

    if (usesGlesOrderBuffer(m_orderBuf)) {
        const GlesVertexRecords &records = glesRecords.at(this);
        const auto fs = Binding::FragmentStage;
        const auto vs = Binding::VertexStage;
        set.srb->setBindings({
            Binding::uniformBuffer(0, vs, m_viewUbuf),
            Binding::bufferLoad(2, fs, m_primBuf),
            Binding::bufferLoad(3, fs, m_stateBuf),
            Binding::bufferLoad(5, fs, m_clipBuf),
            Binding::sampledTextures(7, fs, shaderTextureCount, texSamplers.data()),
            Binding::bufferLoad(gradientBufferBinding, fs, m_gradientBuf),
            Binding::sampledTexture(PrimTextureBinding, vs, records.prims.get(), records.sampler.get()),
            Binding::sampledTexture(StateTextureBinding, vs, records.states.get(), records.sampler.get()),
            Binding::sampledTexture(RootTextureBinding, vs, records.roots.get(), records.sampler.get())
        });
    } else {
        setQuadBindings(set.srb, m_vertexClipping, texSamplers.data(), m_viewUbuf,
                        m_primBuf, m_stateBuf, m_cullActive ? m_culledOrderBuf : m_orderBuf,
                        m_clipBuf, m_rootBuf, m_gradientBuf);
    }
    if (needsCreate)
        return createSrb(set.srb, "shader resource bindings");
    set.srb->updateResources(QRhiShaderResourceBindings::BindingsAreSorted);
    return true;
}

bool Renderer::ensurePipelines()
{
    const QSGRenderTarget &rt(renderTarget());
    const int sampleCount = rt.rt->sampleCount();
    auto *gles = usesGlesOrderBuffer(m_orderBuf) ? &glesRecords.at(this) : nullptr;
    auto *startup = gles ? nullptr : &deferredQuadPipelines[this];
    auto &passFormat = gles ? gles->passFormat : startup->passFormat;
    auto format = rt.rpDesc->serializedFormat();
    const bool sameTarget = m_pipelineSampleCount == sampleCount && passFormat == format
            && m_sharedGeneration == m_shared->generation;
    if (sameTarget) {
        m_pipelineRpDesc = rt.rpDesc;
        if (gles ? gles->resolved
                 : (!startup->active && m_opaquePipeline
                    && (!m_hasSubpixelRuns || m_subpixelPipelinesResolved))) {
            return true;
        }
    } else {
        m_pipelineRpDesc = nullptr;
        passFormat = std::move(format);
        m_pipelineSampleCount = 0;
        m_sharedGeneration = m_shared->generation;
        memset(m_arenaPipelines, 0, sizeof(m_arenaPipelines));
        for (SlowElement &e : m_slowElems) {
            e.pipeline = nullptr;
            e.needsPrepare = true;
        }
        deleteAllAndClear(m_slowPipelines, m_stencilPipelines);
        m_stencilChains.clear();
        deleteAndNull(m_tilePipeline);
        if (gles)
            gles->pipelines = {};
    }

    if (startup && canDeferQuadPipelines(m_rhi)) {
        const auto targetType = rt.rt->resourceType();
        const bool deferForTarget = targetType == QRhiResource::SwapChainRenderTarget
                || (targetType == QRhiResource::TextureRenderTarget
                    && (m_rhi->backend() == QRhi::Vulkan || m_rhi->backend() == QRhi::OpenGLES2));
        if (!m_runs.empty() && !startup->failed && sampleCount == 1 && deferForTarget) {
            if (sameTarget && startup->active && startup->resolved)
                return true;

            const auto resolveDemand = [&] {
                const quint64 key = (quint64(qHash(passFormat)) << 24)
                        | (quint64(sampleCount) << 8);
                const DeferredPipelineBuilder builder{m_rhi, m_shared, rt, m_srb, key, m_vertexClipping,
                    m_curveUnified, m_arenaIcbEnabled};
                unsigned subpixelFallback = 0;
                const auto subpixel = [&](bool noClip) -> QRhiGraphicsPipeline * {
                    const unsigned required = startup->subpixelRequired & (noClip ? 0xcu : 0x3u);
                    if (!required)
                        return nullptr;
                    auto *pipeline = builder.quad(false, noClip, true);
                    if (!pipeline)
                        subpixelFallback |= required;
                    return pipeline;
                };
                m_subpixelPipeline = subpixel(false);
                m_subpixelNoClipPipeline = subpixel(true);

                QRhiGraphicsPipeline **quadSlots[] = {&m_opaquePipeline, &m_alphaPipeline,
                    &m_opaqueNoClipPipeline, &m_alphaNoClipPipeline};
                const unsigned regular = startup->required | subpixelFallback;
                for (unsigned i = 0; i < std::size(quadSlots); ++i) {
                    auto &slot = *quadSlots[i];
                    slot = nullptr;
                    const unsigned bit = 1u << i;
                    if (regular & bit) {
#if defined(Q_OS_WIN) && QT_CONFIG(opengl)
                        if (i == 3 && m_subpixelTextSupported && m_rhi->backend() == QRhi::OpenGLES2
                                && !m_shared->bindlessLayout && !(subpixelFallback & bit))
                            slot = builder.sharedAlphaPipeline(m_context);
#endif
                        if (!slot)
                            slot = builder.quad(i % 2 == 0, i >= 2, false, i == 2 && startup->simpleOpaque);
                        if (!slot)
                            return false;
                    }
                }

                memset(m_arenaPipelines, 0, sizeof(m_arenaPipelines));
                for (quint64 mask = startup->arenaRequired; mask; mask &= mask - 1) {
                    const unsigned index = std::countr_zero(mask);
                    const unsigned family = index / 8;
                    const unsigned topology = (index >> 2) & 1u;
                    const unsigned opaque = (index >> 1) & 1u;
                    const unsigned noClip = index & 1u;
                    auto &slot = m_arenaPipelines[family][topology][opaque][noClip];
                    slot = builder.arena(ArenaFamily(family), topology, opaque, noClip);
                    if (!slot)
                        return false;
                }
                return true;
            };
            if (resolveDemand()) {
                if (!startup->active && !startup->required && !startup->subpixelRequired && !startup->arenaRequired)
                    qCDebug(lcGpuRenderer, "no built-in quad pipelines needed for slow-only scene");
                startup->active = startup->resolved = true;
                m_subpixelPipelinesResolved = true;
                m_pipelineRpDesc = rt.rpDesc;
                m_pipelineSampleCount = sampleCount;
                return true;
            }
            startup->failed = true;
            m_pipelineRpDesc = nullptr;
        }
        startup->active = startup->resolved = false;
        m_opaqueNoClipPipeline = m_alphaNoClipPipeline = nullptr;
    }

    m_opaquePipeline = m_alphaPipeline = nullptr;
    m_subpixelPipelinesResolved = false;

    if (gles) {
        auto &records = *gles;
        for (;;) {
            const bool basic = records.sceneIsBasic;
            const bool compact = records.sceneIsCompact;
            const bool scissor = records.usesScissor;
            const bool split = compact && records.opaqueIsBasic
                    && (!(records.requiredPipelines & 1u) || records.scissorOnly());
            auto &p = records.pipelines;
            bool &single = records.usesOnlyFirstSampler;
#if defined(Q_OS_ANDROID) && QT_CONFIG(opengl)
            if (single && !(records.requiredPipelines & 3u) && startupProgram.exists()
                    && (p.basic.plain[0] || p.basic.plain[1]
                        || (*startupProgram)->readyFor.load(std::memory_order_acquire) == QRhi::OpenGLES2))
                single = false;
#endif
            auto &active = !basic ? p.standard : single ? p.singleSampler : p.basic;
            auto &clipped = compact ? p.compact : !scissor ? active.clipped
                    : single ? p.singleSamplerScissor : p.scissor;
            const auto slotFor = [&](unsigned i) -> auto & {
                if (!compact && i >= 2)
                    return active.plain[i - 2];
                return split && !(i & 1u) ? p.scissor[0] : clipped[i & 1u];
            };
            unsigned pending = records.requiredPipelines;
            if (compact)
                pending = (pending | (pending >> 2)) & 3u;
            for (; pending; pending &= pending - 1) {
                const unsigned i = std::countr_zero(pending);
                auto &slot = slotFor(i);
                if (slot)
                    continue;
#if defined(Q_OS_ANDROID) && QT_CONFIG(opengl)
                if (compact && compactProgram.exists())
                    (*compactProgram)->seed(m_rhi, nullptr);
                else if (basic && startupProgram.exists())
                    (*startupProgram)->seed(m_rhi, nullptr);
#endif
                slot.reset(createGlesQuad({m_rhi, m_shared, rt, m_srb}, records, i, split && i == 0));
                if (!slot)
                    break;
                qCDebug(lcGpuRenderer, "created GLES pipeline slot %u (compact=%d basic=%d scissor=%d)",
                        i, compact, basic, scissor);
            }
            if (!pending) {
                m_opaquePipeline = slotFor(0).get();
                m_alphaPipeline = slotFor(1).get();
                m_opaqueNoClipPipeline = slotFor(2).get();
                m_alphaNoClipPipeline = slotFor(3).get();
                records.resolved = true;
                break;
            }
            if (!basic && !compact)
                return false;
            const bool simple = split && (pending & 1u);
            records.basicProgramsFailed |= simple || basic;
            if (simple) {
                records.opaqueIsBasic = false;
            } else {
                records.compactProgramsFailed |= compact;
                records.sceneIsBasic = records.sceneIsCompact = false;
                records.usesOnlyFirstSampler = records.usesScissor = false;
            }
        }
        m_subpixelPipelinesResolved = true;
    } else if (!ensureBuiltinMaterialPipelines(rt, sampleCount)) {
        return false;
    }

    m_pipelineRpDesc = rt.rpDesc;
    m_pipelineSampleCount = sampleCount;
    return true;
}

bool Renderer::prepareFrame(QRhiResourceUpdateBatch *rub)
{
    if (renderTarget().multiViewCount >= 2) [[unlikely]] {
        static std::atomic_flag warned;
        if (!warned.test_and_set(std::memory_order_relaxed))
            qCWarning(lcGpuRenderer, "Multiview render targets are not supported; no content rendered");
        m_needsFullRebuild = true;
        m_sceneReady = m_tiledThisFrame = false;
        return false;
    }

    QElapsedTimer timer;
    const bool logFrames = lcGpuRenderer().isDebugEnabled();
    if (logFrames)
        timer.start();

    if (!m_needsFullRebuild && !m_needsStructuralUpdate
            && (m_noOpaquePass || !m_slowElems.empty())
            && hasDepthUnawareRenderNode() != m_noOpaquePass) {
        m_needsFullRebuild = true;
    }

    if (m_needsFullRebuild)
        rebuildScene(rub);
    else if (m_needsStructuralUpdate)
        structuralUpdateScene(rub);
    else if (!m_dirtyStateRoots.empty() || !m_dirtyPrimNodes.isEmpty())
        applyIncrementalUpdates(rub);

    if (refreshGlyphCacheTextureEntries())
        applyIncrementalUpdates(rub);

    if (m_textureSetSrbsDirty && m_rhi->backend() == QRhi::OpenGLES2) {
        const bool samplerConflict = std::ranges::any_of(m_textureSets, [](const TextureSet &set) {
            const std::span<const TexRef> entries(set.entries);
            for (size_t i = 1; i < entries.size(); ++i) {
                if (conflictingSampler(entries.first(i), entries[i].texture, entries[i].sampler))
                    return true;
            }
            return false;
        });
        if (samplerConflict)
            rebuildScene(rub);
    }

    const qint64 tPatch = logFrames ? timer.nsecsElapsed() : 0;
    m_sceneReady = !m_prims.empty() && ensureResources(rub) && ensurePipelines();
    if (m_sceneReady && usesGlesOrderBuffer(m_orderBuf)) {
        auto &records = glesRecords.at(this);
        if (records.clipStorageStale && !records.scissorOnly()) {
            if (!m_resolvedClips.empty())
                rub->uploadStaticBuffer(m_clipBuf, 0, quint32(m_resolvedClips.size() * sizeof(ResolvedClip)),
                                        m_resolvedClips.data());
            records.clipStorageStale = false;
        }
        if (records.storageStale && !records.sceneIsBasic && !records.sceneIsCompact) {
            if (std::exchange(records.clipIndicesMasked, false))
                uploadRecordChanges(rub, records.states.get(), nullptr, std::as_bytes(std::span(m_states)),
                                    sizeof(NodeStateRecord), m_dirtyStates, true);
#if defined(Q_OS_ANDROID)
            const auto restoreInteriors = applyInteriors(m_prims, records.interiors);
#endif
            rub->uploadStaticBuffer(m_primBuf, 0, quint32(m_prims.size() * sizeof(PrimRecord)), m_prims.data());
            rub->uploadStaticBuffer(m_stateBuf, 0, quint32(m_states.size() * sizeof(NodeStateRecord)), m_states.data());
            records.storageStale = false;
        }
    }
    const qint64 tRes = logFrames ? timer.nsecsElapsed() : 0;
    if (m_sceneReady)
        prepareSlowElements(rub);
    m_tiledThisFrame = m_tiledEnabled && m_sceneReady && prepareTiledFrame(rub);
    if (logFrames) {
        qCDebug(lcGpuRenderer, "stages: patch=%lldus resources=%lldus slow=%lldus",
                tPatch / 1000, (tRes - tPatch) / 1000, (timer.nsecsElapsed() - tRes) / 1000);
    }
    return m_sceneReady;
}

void Renderer::buildArenaSpanIcbs(QRhiCommandBuffer *cb, QRhiResourceUpdateBatch **rub)
{
    if (!m_arenaIcbEnabled || !m_sceneReady || m_tiledThisFrame || m_arenaSpans.empty()
            || (!m_arenaIcbsStale && m_arenaSpanIcbs.size() >= m_arenaSpans.size()))
        return;
    m_arenaIcbsStale = false;
    if (m_arenaSpanIcbs.size() < m_arenaSpans.size())
        m_arenaSpanIcbs.resize(m_arenaSpans.size(), nullptr);

    if (QRhiResourceUpdateBatch *batch = std::exchange(*rub, nullptr))
        cb->resourceUpdate(batch);

    for (auto [span, icb] : std::views::zip(std::as_const(m_arenaSpans), m_arenaSpanIcbs)) {
        const QRhiIndirectCommandBuffer::Type type = span.indexed
                ? QRhiIndirectCommandBuffer::IndexedDraws
                : QRhiIndirectCommandBuffer::Draws;
        if (icb && (icb->type() != type || icb->maxCommandCount() < span.count))
            deleteAndNull(icb);
        if (!icb) {
            icb = m_rhi->newIndirectCommandBuffer(type, qMax(span.count, 16u));
            if (!icb->create()) {
                qCWarning(lcGpuRenderer,
                          "Failed to create an arena indirect command buffer; "
                          "using plain indirect multi-draws");
                deleteAllAndClear(m_arenaSpanIcbs);
                m_arenaIcbEnabled = false;
                return;
            }
        }

        QRhiIndirectCommandBufferBuildInfo info;
        info.topology = span.topology == ArenaTopology::TriangleStrip
                ? QRhiGraphicsPipeline::TriangleStrip
                : QRhiGraphicsPipeline::Triangles;
        info.sourceBuffer = m_arenaIndirectBuf;
        info.sourceBufferOffset = span.byteOffset;
        info.commandCount = span.count;
        info.stride = span.indexed ? sizeof(QRhiIndexedIndirectDrawCommand)
                                   : sizeof(QRhiIndirectDrawCommand);
        if (span.indexed) {
            info.indexBuffer = m_arenaIbuf;
            info.indexFormat = arenaIndexFormatFor(span.family);
        }
        cb->buildIndirect(icb, info);
    }
}

bool Renderer::prepareTiledFrame(QRhiResourceUpdateBatch *rub)
{
    const QSGRenderTarget &rt = renderTarget();
    if (rt.rt->sampleCount() != 1
            || (!m_tiledAllowTextureTargets && rt.rt->resourceType() != QRhiResource::SwapChainRenderTarget))
        return false;

    for (quint32 p : m_paintOrder) {
        const auto kind = MaterialKind(m_prims[p].kindTex & 0xffu);
        if ((kind != MaterialKind::FlatColor && kind != MaterialKind::RoundedRect)
                || m_arenaRefs[p].topology != ArenaTopology::None || m_primSlow[p] != SlowNone
                || m_states[m_prims[p].stateIndex].clipIndex != ClipNone)
            return false;
    }

    const auto projection = projectionMatrixWithNativeNDC(0);
    if (!mapsAabbToAabb(projection) || projection(0, 2) || projection(1, 2))
        return false;
    bool invertible;
    const QMatrix4x4 invProj = projection.inverted(&invertible);
    if (!invertible)
        return false;
    const QVector4D sceneA = invProj * QVector4D(-1, -1, 0, 1);
    const QVector4D sceneB = invProj * QVector4D(1, 1, 0, 1);
    const auto [minX, maxX] = std::minmax({sceneA.x(), sceneB.x()});
    const auto [minY, maxY] = std::minmax({sceneA.y(), sceneB.y()});
    const float sceneW = maxX - minX;
    const float sceneH = maxY - minY;
    if (!(sceneW > 0 && sceneH > 0) || !std::isfinite(sceneW) || !std::isfinite(sceneH))
        return false;
    const float pxPerUnit = float(deviceRect().width()) / sceneW;
    const float tileScene = 16.0f / qMax(pxPerUnit, 0.01f);
    constexpr size_t maxTiles = 1u << 20;
    constexpr size_t maxEntries = 1u << 24;
    const float columns = std::ceil(sceneW / tileScene);
    const float rows = std::ceil(sceneH / tileScene);
    if (!(columns >= 1 && columns <= maxTiles && rows >= 1 && rows <= maxTiles))
        return false;
    const int tilesX = int(columns);
    const int tilesY = int(rows);
    using InverseRows = std::array<QVector4D, 3>;
    static_assert(sizeof(InverseRows) == 48);
    if (size_t(tilesX) > maxTiles / size_t(tilesY)
            || m_states.size() > std::numeric_limits<quint32>::max() / sizeof(InverseRows))
        return false;
    const size_t tileCount = size_t(tilesX) * size_t(tilesY);
    size_t entryCount = 0;

    struct Binned { int x0, y0, x1, y1; quint32 prim; };
    QVarLengthArray<Binned, 32> binned;
    binned.reserve(qsizetype(m_paintOrder.size()));
    struct Tile { quint32 count, start; };
    static_assert(sizeof(Tile) == 8);
    m_tileHeaderData.resize(tileCount * sizeof(Tile));
    auto *tiles = ::new (m_tileHeaderData.data()) Tile[tileCount]{};
    const auto visitTiles = [tiles, tilesX](const Binned &b, auto visit) {
        for (int y = b.y0; y <= b.y1; ++y)
            for (int x = b.x0; x <= b.x1; ++x)
                visit(tiles[size_t(y) * tilesX + x]);
    };
    m_tileInvData.resize(qMax<size_t>(m_states.size(), 1) * sizeof(InverseRows));
    quint32 previous = std::numeric_limits<quint32>::max();
    QMatrix4x4 m;
    for (quint32 p : m_paintOrder) {
        const PrimRecord &pr = m_prims[p];
        if (pr.rect[2] <= 0.0f || pr.rect[3] <= 0.0f)
            continue;
        if (pr.stateIndex != previous) {
            previous = pr.stateIndex;
            const NodeStateRecord &st = m_states[previous];
            if (st.rootIndex >= m_roots.size())
                return false;
            auto local = xformMatrix(st.xform);
            local.optimize();
            m = m_roots[st.rootIndex].abs * local;
            constexpr QVector4D depth(0, 0, 1, 0);
            if (m.column(2) != depth)
                m.setColumn(2, depth);
            const QMatrix4x4 inv = m.inverted(&invertible);
            if (!invertible)
                return false;
            const InverseRows rows{ inv.row(0), inv.row(1), inv.row(3) };
            memcpy(m_tileInvData.data() + size_t(previous) * sizeof(rows), rows.data(), sizeof(rows));
        }
        const float margin = pr.antialiasingMargin();
        const QRectF sceneR = m.mapRect(QRectF(pr.rect[0] - margin, pr.rect[1] - margin,
                                               pr.rect[2] + 2.0f * margin,
                                               pr.rect[3] + 2.0f * margin));
        if (sceneR.right() < minX || sceneR.left() > maxX
                || sceneR.bottom() < minY || sceneR.top() > maxY) {
            continue;
        }
        if (!std::isfinite(sceneR.left()) || !std::isfinite(sceneR.right())
                || !std::isfinite(sceneR.top()) || !std::isfinite(sceneR.bottom()))
            return false;
        const auto tile = [tileScene](qreal value, int limit) {
            return int(std::clamp(value / tileScene, qreal(0), qreal(limit - 1)));
        };
        const Binned b{tile(sceneR.left() - minX, tilesX), tile(sceneR.top() - minY, tilesY),
                       tile(sceneR.right() - minX, tilesX), tile(sceneR.bottom() - minY, tilesY), p};
        if (b.x1 < b.x0 || b.y1 < b.y0)
            return false;
        entryCount += size_t(b.x1 - b.x0 + 1) * size_t(b.y1 - b.y0 + 1);
        if (entryCount > maxEntries)
            return false;
        binned.push_back(b);
        visitTiles(b, [](Tile &t) { ++t.count; });
    }

    quint32 total = 0;
    for (Tile &t : std::span(tiles, tileCount)) {
        t.start = total;
        total += std::exchange(t.count, 0u);
    }
    Q_ASSERT(total == entryCount);
    m_tileEntryData.resize(qMax<size_t>(entryCount, 1) * sizeof(quint32));
    auto *entries = reinterpret_cast<quint32 *>(m_tileEntryData.data());
    for (const Binned &b : binned)
        visitTiles(b, [&](Tile &t) { entries[t.start + t.count++] = b.prim; });

    struct TileUniform {
        float projection[16], corners[3][4], grid[4], counts[4];
    };
    static_assert(sizeof(TileUniform) == 144);
    const auto storage = { std::tie(m_tileHeaderBuf, m_tileHeaderData),
                           std::tie(m_tileEntryBuf, m_tileEntryData), std::tie(m_tileInvBuf, m_tileInvData) };
    for (auto [buf, data] : storage) {
        if (!ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static, QRhiBuffer::StorageBuffer,
                                  data.size(), m_tileSrbDirty))
            return false;
    }
    if (!ensureBufferCapacity(m_rhi, m_tileUbuf, QRhiBuffer::Dynamic,
                              QRhiBuffer::UniformBuffer, sizeof(TileUniform), m_tileSrbDirty))
        return false;
    for (auto [buf, data] : storage)
        rub->uploadStaticBuffer(buf, 0, quint32(data.size()), data.data());
    TileUniform tu{
        .projection = {},
        .corners = {{minX, minY}, {minX + 2 * sceneW, minY}, {minX, minY + 2 * sceneH}},
        .grid = {minX, minY, 1.0f / tileScene, float(tilesX)},
        .counts = {float(tilesY)}
    };
    memcpy(tu.projection, projectionMatrix(0).constData(), sizeof(tu.projection));
    rub->updateDynamicBuffer(m_tileUbuf, 0, sizeof(tu), &tu);

    if (!m_tileSrb || m_tileSrbDirty) {
        if (!m_tileSrb)
            m_tileSrb = m_rhi->newShaderResourceBindings();
        constexpr auto fs = Binding::FragmentStage;
        m_tileSrb->setBindings({
            Binding::uniformBuffer(0, Binding::VertexStage | fs, m_tileUbuf),
            Binding::bufferLoad(2, fs, m_primBuf),
            Binding::bufferLoad(3, fs, m_stateBuf),
            Binding::bufferLoad(gradientBufferBinding, fs, m_gradientBuf),
            Binding::bufferLoad(10, fs, m_tileInvBuf),
            Binding::bufferLoad(11, fs, m_tileHeaderBuf),
            Binding::bufferLoad(tileEntryBufferBinding, fs, m_tileEntryBuf),
        });
        if (!createSrb(m_tileSrb, "tile eval SRB"))
            return false;
        m_tileSrbDirty = false;
    }

    if (!m_tilePipeline) {
        if (!ensureShader(m_tileVs, ":/qt-project.org/scenegraph/shaders_ng/gpu/tileeval.vert.qsb"_L1)
                || !ensureShader(m_tileFs, ":/qt-project.org/scenegraph/shaders_ng/gpu/tileeval.frag.qsb"_L1))
            return false;
        auto ps = std::unique_ptr<QRhiGraphicsPipeline>(m_rhi->newGraphicsPipeline());
        setPipelineShaders(ps.get(), m_tileVs, m_tileFs);
        setPipelineTarget(ps.get(), m_tileSrb, rt);
        ps->setTargetBlends({ QRhiGraphicsPipeline::TargetBlend{ .enable = true } });
        if (!ps->create()) {
            qCWarning(lcGpuRenderer, "Failed to create tile eval pipeline");
            return false;
        }
        m_tilePipeline = ps.release();
    }

    return true;
}

QRhiResourceUpdateBatch *Renderer::recordCullPass(QRhiCommandBuffer *cb,
                                                  QRhiResourceUpdateBatch *rub)
{
    m_cullThisFrame = m_cullEnabled && m_sceneReady && m_hasCullableRuns
            && !m_tiledThisFrame;
    if (!m_cullThisFrame)
        return rub;
    if (QRhiShaderResourceBindings *table = m_shared->cullTable) {
        if (m_shared->cullTableOwner != this) {
            const Binding::BufferBinding inputs[] = {
                { m_cullUbuf }, { m_primBuf }, { m_stateBuf }, { m_rootBuf }, { m_orderBuf }
            };
            bool ok = true;
            for (size_t i = 0; i < std::size(inputs); ++i)
                ok &= table->updateResourceArray(int(i), 0, 1, &inputs[i]);
            const Binding::BufferBinding outputs[] = {
                { m_cullScratchBuf }, { m_cullChunkBuf }, { m_culledOrderBuf }, { m_indirectBuf }
            };
            const Binding::BufferBinding runs { m_cullRunBuf };
            ok &= table->updateResourceArray(5, 0, std::size(outputs), outputs);
            ok &= table->updateResourceArray(6, 0, 1, &runs);
            if (!ok) {
                m_shared->cullTableOwner = nullptr;
                m_cullEnabled = m_cullActive = m_cullThisFrame = false;
                for (TextureSet &set : m_textureSets)
                    m_sceneReady &= updateTextureSet(set, true);
                m_textureSetSrbsDirty = !m_sceneReady;
                return rub;
            }
            m_shared->cullTableOwner = this;
        }
        cb->beginComputePass(rub);
        cb->setComputePipeline(m_shared->bindlessCullPipeline);
        cb->setShaderResources(table);
        for (quint32 phase = 0; phase < 3; ++phase) {
            const quint32 args[] = { phase, 0 };
            cb->setPushConstants(0, sizeof(args), args);
            cb->dispatch(phase == 1 ? 1 : int(m_cullChunkCount), 1, 1);
        }
    } else {
        const auto runStage = [cb](QRhiComputePipeline *pipeline, QRhiShaderResourceBindings *srb, int groups) {
            cb->setComputePipeline(pipeline);
            cb->setShaderResources(srb);
            cb->dispatch(groups, 1, 1);
        };
        cb->beginComputePass(rub);
        runStage(m_shared->cullFlagsPipeline, m_cullFlagsSrb, int(m_cullChunkCount));
        runStage(m_shared->cullScanPipeline, m_cullScanSrb, 1);
        runStage(m_shared->cullScatterPipeline, m_cullScatterSrb, int(m_cullChunkCount));
    }
    cb->endComputePass();
    return nullptr;
}

void Renderer::bindTextureSet(QRhiCommandBuffer *cb, const Run &run,
                              QRhiGraphicsPipeline *pipeline, DrawBindings &bound)
{
    const TextureSet &set = m_textureSets[run.setIndex];
    if (bound.pipeline != pipeline || bound.srb != set.srb) {
        cb->setShaderResources(set.srb);
        bound.pipeline = pipeline;
        bound.srb = set.srb;
        ++bound.count;
    }
    if (m_shared->bindlessLayout) {
        const BindlessPage &page = *set.page;
        const quint32 draw[] = { run.base, quint32(page.sceneIndex), quint32(page.textureRange.x()) };
        cb->setPushConstants(0, sizeof(draw), draw);
    } else if (!usesGlesOrderBuffer(m_orderBuf) && run.arenaTopology == ArenaTopology::None) {
        cb->setPushConstants(0, sizeof(run.base), &run.base);
    }
}

bool Renderer::usesRhiTexture(QRhiTexture *texture) const
{
    for (const TextureSet &set : m_textureSets) {
        if (std::ranges::contains(set.entries, texture, &TexRef::texture))
            return true;
    }
    for (const SlowElement &e : m_slowElems) {
        if (!e.srb)
            continue;
        for (const auto &binding : std::span(e.srb->cbeginBindings(), e.srb->cendBindings())) {
            const auto *d = QRhiImplementation::shaderResourceBindingData(binding);
            if ((d->type() == Binding::SampledTexture || d->type() == Binding::Texture)
                    && std::ranges::contains(d->stex().texSamplers, texture, &Binding::TextureAndSampler::tex))
                return true;
        }
    }
    return false;
}

#if defined(Q_OS_WIN)
static void packAtlasUploads(QRhiResourceUpdateBatch *rub)
{
    using Batch = QRhiResourceUpdateBatchPrivate;
    auto *batch = Batch::get(rub);
    for (int i = 0; i < batch->activeTextureOpCount; ++i) {
        auto &op = batch->textureOps[i];
        if (op.type != Batch::TextureOp::Upload || !op.dst || op.subresDesc.size() != 5
                || (op.dst->format() != QRhiTexture::RGBA8 && op.dst->format() != QRhiTexture::BGRA8))
            continue;
        auto &entries = op.subresDesc;
        const auto &center = entries[4].desc;
        const QImage src = center.image();
        if (src.isNull() || src.width() > 256 || src.height() > 256
                || (src.format() != QImage::Format_ARGB32_Premultiplied
                    && src.format() != QImage::Format_RGBA8888_Premultiplied && src.format() != QImage::Format_RGB32)
                || !center.data().isEmpty() || center.dataStride()
                || !center.sourceSize().isEmpty() || !center.sourceTopLeft().isNull()
                || entries[4].level || entries[4].layer)
            continue;
        const int w = src.width(), h = src.height();
        const auto point = center.destinationTopLeft();
        const auto limit = op.dst->pixelSize();
        if (point.x() < 1 || point.y() < 1 || limit.width() <= w || limit.height() <= h
                || point.x() >= limit.width() - w || point.y() >= limit.height() - h)
            continue;
        const auto origin = point - QPoint(1, 1);
        const auto strip = [&](int slot, QPoint delta, QSize size) {
            const auto &s = entries[slot];
            const auto &d = s.desc;
            return s.level == 0 && s.layer == 0 && d.sourceSize() == size && d.sourceTopLeft().isNull()
                    && d.destinationTopLeft() == origin + delta && !d.dataStride()
                    && d.image().isNull() && d.data().size() >= size.width() * size.height() * 4;
        };
        if (!strip(0, {0, 0}, {w + 2, 1}) || !strip(1, {0, h + 1}, {w + 2, 1})
                || !strip(2, {0, 1}, {1, h}) || !strip(3, {w + 1, 1}, {1, h}))
            continue;
        QImage padded(w + 2, h + 2, src.format());
        if (padded.isNull())
            continue;
        memcpy(padded.scanLine(0), entries[0].desc.data().constData(), (w + 2) * 4);
        memcpy(padded.scanLine(h + 1), entries[1].desc.data().constData(), (w + 2) * 4);
        const auto left = entries[2].desc.data();
        const auto right = entries[3].desc.data();
        for (int y = 0; y < h; ++y) {
            auto *line = padded.scanLine(y + 1);
            memcpy(line, left.constData() + y * 4, 4);
            memcpy(line + 4, src.constScanLine(y), w * 4);
            memcpy(line + (w + 1) * 4, right.constData() + y * 4, 4);
        }
        QRhiTextureSubresourceUploadDescription desc(padded);
        desc.setDestinationTopLeft(origin);
        entries[0].desc = desc;
        entries.resize(1);
    }
}
#endif

void Renderer::render()
{
    const QSGRenderTarget &rt(renderTarget());
    if (!rt.rt)
        return;

    if (m_shared->layerAtlas)
        m_shared->layerAtlas->flush(rt.cb);

    const auto drawBatch = [this, &rt](FallbackBatch *batch, QRhiResourceUpdateBatch *updates = nullptr) {
        if (updates) {
            rt.cb->resourceUpdate(updates);
        } else if (!batch || std::exchange(batch->gpuReleaseDeferred, false)) {
            destroyGpuResources();
            m_slowElems.clear();
        }
        if (!batch) {
            clearAll(m_dirtyStateRoots, m_dirtyPrimNodes, m_nodeToPrim, m_nodeToSlow, m_primTex,
                     m_roots, m_nodeToRootSlot, m_promotedRoots, m_opacityCulledNodes, m_slackNodes,
                     m_clipNodeToIndex, m_clips);
            m_needsFullRebuild = true;
            m_sceneReady = false;
            batch = new FallbackBatch(m_context, QSGRendererInterface::RenderMode2D);
            batch->setParent(this);
            batch->gpuReleaseDeferred = updates != nullptr;
#if defined(Q_OS_ANDROID)
            if (!updates && rt.multiViewCount < 2)
                batch->smallLayerGeneration = m_contentGeneration;
#endif
        }
        const auto &callbacks = m_renderPassRecordingCallbacks;
        batch->setRenderPassRecordingCallbacks(callbacks.start, callbacks.end, callbacks.userData);
        batch->draw(*this);
    };
    auto *batch = m_needsFullRebuild ? fallbackBatch(this) : nullptr;
#if defined(Q_OS_ANDROID)
    if (m_needsFullRebuild && m_prims.empty() && (!batch || batch->smallLayerGeneration)) {
        constexpr int maxLayerRects = 2;
        const auto *root = rootNode();
        const int count = root ? subtreeRenderableCount(root) : 0;
        const bool layer = root && root->parent() && count <= maxLayerRects
                && rt.rt->resourceType() == QRhiResource::TextureRenderTarget;
        if (batch) {
            if (rt.multiViewCount >= 2)
                batch->smallLayerGeneration = 0;
            else if (!layer || (batch->smallLayerGeneration != m_contentGeneration && !isRectLayer(root)))
                delete std::exchange(batch, nullptr);
            else
                batch->smallLayerGeneration = m_contentGeneration;
        } else if (layer && count && rt.multiViewCount < 2 && m_rhi->backend() == QRhi::Vulkan
                   && !LayerAtlas::isEnabled() && isRectLayer(root)) {
            const auto driver = m_rhi->driverInfo();
            if (driver.vendorId == MaliG72::VendorId && driver.deviceId == MaliG72::DeviceId)
                return drawBatch(nullptr);
        }
    }
#endif
    if (batch || (rt.multiViewCount >= 2 && m_rhi->isFeatureSupported(QRhi::MultiView))) [[unlikely]]
        return drawBatch(batch);

    QElapsedTimer timer;
    const bool logFrames = lcGpuRenderer().isDebugEnabled();
    if (logFrames)
        timer.start();
    const bool wasFullRebuild = m_needsFullRebuild;
    const bool wasReady = m_sceneReady;

    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    if (!prepareFrame(rub) && !m_order.empty() && !m_skippedNodes && rt.multiViewCount < 2
            && !m_rhi->isDeviceLost()) [[unlikely]] {
        qCWarning(lcGpuRenderer, "GPU scene preparation failed; switching to the batch renderer");
        return drawBatch(nullptr, rub);
    }
#if defined(Q_OS_WIN)
    if (m_rhi->backend() == QRhi::D3D12)
        packAtlasUploads(rub);
#endif
    const qint64 t0 = logFrames ? timer.nsecsElapsed() : 0;
    rub = recordCullPass(rt.cb, rub);
    buildArenaSpanIcbs(rt.cb, &rub);

#if defined(Q_OS_ANDROID)
    QRhiCommandBuffer::BeginPassFlags passFlags = QRhiCommandBuffer::ExternalContent;
    if (rt.rt->resourceType() == QRhiResource::TextureRenderTarget
            && m_rhi->backend() == QRhi::Vulkan && m_slowElems.empty()
            && !m_renderPassRecordingCallbacks.start && !m_renderPassRecordingCallbacks.end)
        passFlags = {};
#else
    constexpr auto passFlags = QRhiCommandBuffer::ExternalContent;
#endif
    rt.cb->beginPass(rt.rt, clearColor(), QRhiDepthStencilClearValue(1.0f, 0), rub, passFlags);
    const qint64 t1 = logFrames ? timer.nsecsElapsed() : 0;

    if (m_renderPassRecordingCallbacks.start)
        m_renderPassRecordingCallbacks.start(m_renderPassRecordingCallbacks.userData);

    DrawBindings bound;
    if (m_sceneReady) {
        const QRect vr = deviceViewport(*this);
        const QRhiViewport viewport(vr.x(), vr.y(), vr.width(), vr.height());
        recordDraws(rt.cb, viewport, bound);
        if (!wasReady && m_sceneReady) [[unlikely]]
            rendererData(this, usesGlesOrderBuffer(m_orderBuf)).retryRequested = false;
    }
    if (m_renderPassRecordingCallbacks.end)
        m_renderPassRecordingCallbacks.end(m_renderPassRecordingCallbacks.userData);

    const qint64 t2 = logFrames ? timer.nsecsElapsed() : 0;
    rt.cb->endPass();

    if (logFrames) {
        qCDebug(lcGpuRenderer,
                "frame: prims=%zu runs=%zu spans=%zu icb=%d sets=%zu tables=%lld fastBinds=%d clips=%zu roots=%zu "
                "rebuild=%d prepare=%lldus beginPass=%lldus draws=%lldus cull=%d tiled=%d "
                "gpu=%.0fus",
                m_prims.size(), m_runs.size(), m_arenaSpans.size(),
                (m_arenaIcbEnabled && !m_arenaSpanIcbs.empty()) ? 1 : 0, m_textureSets.size(),
                qint64(m_shared->graphicsTables.size()), bound.count, m_clips.size(), m_roots.size(),
                wasFullRebuild, t0 / 1000, (t1 - t0) / 1000,
                (t2 - t1) / 1000, m_cullThisFrame ? 1 : 0, m_tiledThisFrame ? 1 : 0,
                rt.cb->lastCompletedGpuTime() * 1e6);
    }

    if (!m_sceneReady && !m_order.empty() && rt.multiViewCount < 2 && !m_rhi->isDeviceLost()) {
        const auto type = rt.rt->resourceType();
        auto *sc = type == QRhiResource::SwapChainRenderTarget
                ? static_cast<QRhiSwapChainRenderTarget *>(rt.rt)->swapChain() : nullptr;
        auto *win = sc ? sc->window() : nullptr;
        if ((win || type == QRhiResource::TextureRenderTarget)
                && !std::exchange(rendererData(this, usesGlesRecords(m_rhi, m_orderBuf)).retryRequested, true)) {
            qCWarning(lcGpuRenderer, "Scene preparation failed; requesting one redraw");
            if (win)
                QMetaObject::invokeMethod(win, &QWindow::requestUpdate, Qt::QueuedConnection);
            else
                Q_EMIT sceneGraphChanged();
        }
    }
}

void Renderer::recordDraws(QRhiCommandBuffer *cb, const QRhiViewport &viewport, DrawBindings &bound)
{
    if (m_tiledThisFrame) {
        cb->setGraphicsPipeline(m_tilePipeline);
        cb->setViewport(viewport);
        cb->setShaderResources(m_tileSrb);
        bound.pipeline = nullptr;
        cb->draw(3);
        return;
    }

    const bool gles = usesGlesOrderBuffer(m_orderBuf);
    const auto *records = gles ? &glesRecords.at(this) : nullptr;
    bool viewportSet = false;
    const auto bindRun = [&](const Run &run, QRhiGraphicsPipeline *pipeline) {
        if (!viewportSet || bound.pipeline != pipeline)
            cb->setGraphicsPipeline(pipeline);
        if (!std::exchange(viewportSet, true))
            cb->setViewport(viewport);
        bindTextureSet(cb, run, pipeline, bound);
        if (gles) {
            const QRhiCommandBuffer::VertexInput input(m_orderBuf, run.base * sizeof(quint32));
            cb->setVertexInput(0, 1, &input);
        }
    };
#if defined(Q_OS_ANDROID)
    const auto hidden = hiddenBlocks(this, gles, m_order.size());
    const auto *scissors = records ? &records->scissors : nullptr;
#endif
    quint32 activeStencil = ClipNone;
    int lastStencilRef = 0;
    std::optional<ArenaFamily> boundArena;
    for (size_t i = 0; i < m_runs.size(); ++i) {
#if defined(Q_OS_ANDROID)
        Run run = m_runs[i];
        if ((run.slow || run.arenaTopology == ArenaTopology::None) && !hidden.empty()
                && !QuadBlock::trim(run.base, run.count, hidden))
            continue;
#else
        const Run &run = m_runs[i];
#endif
        if (run.slow) {
            bound.pipeline = nullptr;
            for (quint32 primIndex : std::span(m_order).subspan(run.base, run.count)) {
                const SlowElement &e = m_slowElems[m_primSlow[primIndex]];
                if (e.node && !e.vertexCount)
                    continue;
                const quint32 clip = e.stencil ? m_states[e.stateIndex].clipIndex : activeStencil;
                if (clip != activeStencil) {
                    auto it = m_stencilChains.find(clip);
                    if (it == m_stencilChains.end()) {
                        m_sceneReady = false;
                        continue;
                    }
                    if (it->draws.front().stencilRef <= lastStencilRef) {
                        if (auto reset = m_stencilChains.find(ClipNone); reset != m_stencilChains.end())
                            stampStencilChain(*reset, viewport);
                    }
                    stampStencilChain(*it, viewport);
                    lastStencilRef = it->testRef;
                    activeStencil = clip;
                }
                if (e.renderNode) {
                    drawRenderNode(e, viewport);
                    activeStencil = ClipNone;
                } else {
                    drawSlowElement(e, viewport);
                }
            }
            viewportSet = false;
            boundArena.reset();
        } else if (run.arenaTopology == ArenaTopology::None) {
            auto *pipeline = run.hasClips ? m_subpixelPipeline : m_subpixelNoClipPipeline;
            if (!run.hasSubpixelText || !pipeline)
                pipeline = run.opaque ? (run.hasClips ? m_opaquePipeline : m_opaqueNoClipPipeline)
                                      : (run.hasClips ? m_alphaPipeline : m_alphaNoClipPipeline);
            std::optional<QRhiScissor> clip;
#if defined(Q_OS_ANDROID)
            if (records ? records->sceneIsBasic && records->usesScissor && run.hasClips
                        : pipeline->flags().testFlag(QRhiGraphicsPipeline::UsesScissor)) {
                if (!scissors)
                    scissors = &deferredQuadPipelines.at(this).scissors;
                const auto &ranges = *scissors;
                if (!m_cullThisFrame && !ranges.empty()) {
                    constexpr quint32 SkipVertexClip = 1u << 31;
                    quint32 first = run.base;
                    const quint32 end = first + run.count;
                    auto it = first ? std::ranges::upper_bound(ranges, first, {}, &ClipRange::end)
                                    : ranges.cbegin();
                    for (; it != ranges.cend() && first < end; ++it) {
                        const auto [index, limit] = *it;
                        const auto scissor = scissorForClip(index);
                        if (!isEmptyScissor(scissor)) {
                            Q_ASSERT(gles || !(first & SkipVertexClip));
                            run.base = gles ? first : first | SkipVertexClip;
                            bindRun(run, pipeline);
                            cb->setScissor(scissor);
                            cb->draw(4, std::min(end, limit) - first);
                        }
                        first = limit;
                    }
                    continue;
                }
                clip = scissorForClip(ClipNone);
            }
#endif
            if (records && records->sceneIsCompact) {
                const bool scissor = records->usesScissor && run.hasClips
                        && (records->shaderClipRuns.isEmpty() || !records->shaderClipRuns.testBit(qsizetype(i)));
                const quint32 index = scissor ? m_states[m_prims[m_order[run.base]].stateIndex].clipIndex : ClipNone;
                clip = scissorForClip(index);
                if (isEmptyScissor(*clip))
                    continue;
            }
            bindRun(run, pipeline);
            if (clip)
                cb->setScissor(*clip);
            if (m_cullThisFrame) {
                cb->drawIndirect(m_indirectBuf, quint32(i) * sizeof(QRhiIndirectDrawCommand), 1);
                continue;
            }
            cb->draw(4, run.count);
        } else {
            const auto &family = m_arenaPipelines[std::to_underlying(run.arenaFamily)];
            bindRun(run, family[run.arenaTopology != ArenaTopology::TriangleStrip][run.opaque][!run.hasClips]);
            if (boundArena != run.arenaFamily) {
                const QRhiCommandBuffer::VertexInput vin[] = {
                    { m_arenaVbuf, 0 }, { m_arenaInstanceBuf, 0 }
                };
                cb->setVertexInput(0, 2, vin, m_arenaIbuf, 0, arenaIndexFormatFor(run.arenaFamily));
                boundArena = run.arenaFamily;
            }
            if (run.arenaSpanCount > 0) {
                for (quint32 s = 0; s < run.arenaSpanCount; ++s) {
                    const quint32 spanIndex = run.firstArenaSpan + s;
                    const ArenaSpan &span = m_arenaSpans[spanIndex];
                    if (spanIndex < m_arenaSpanIcbs.size() && m_arenaSpanIcbs[spanIndex])
                        cb->executeIndirect(m_arenaSpanIcbs[spanIndex]);
                    else if (span.indexed)
                        cb->drawIndexedIndirect(m_arenaIndirectBuf, span.byteOffset, span.count,
                                                sizeof(QRhiIndexedIndirectDrawCommand));
                    else
                        cb->drawIndirect(m_arenaIndirectBuf, span.byteOffset, span.count,
                                         sizeof(QRhiIndirectDrawCommand));
                }
            } else {
                for (quint32 primIndex : std::span(m_order).subspan(run.base, run.count)) {
                    const ArenaRef &ref = m_arenaRefs[primIndex];
                    if (ref.indexCount > 0)
                        cb->drawIndexed(ref.indexCount, 1, ref.firstIndex,
                                        qint32(ref.firstVertex), primIndex);
                    else
                        cb->draw(ref.vertexCount, 1, ref.firstVertex, primIndex);
                }
            }
        }
    }
}

}

QT_END_NAMESPACE
