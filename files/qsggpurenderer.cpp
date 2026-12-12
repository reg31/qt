// Copyright (C) 2026 The Qt Company Ltd.
// SPDX-License-Identifier: LicenseRef-Qt-Commercial OR LGPL-3.0-only OR GPL-2.0-only OR GPL-3.0-only

#include "qsggpurenderer_p.h"
#include "qsggpulayeratlas_p.h"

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
#include <limits>
#include <memory>
#include <numeric>
#include <span>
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

namespace {
constexpr int gradientBufferBinding = 8;
constexpr int cullChunkBufferBinding = 9;
constexpr int tileEntryBufferBinding = 12;
constexpr int RecordsPerRow = 256;
constexpr int PrimTextureBinding = 10;
constexpr int StateTextureBinding = 11;
constexpr int RootTextureBinding = 12;

template <typename... T>
void deleteAndNull(T *&...objects)
{
    ((delete objects, objects = nullptr), ...);
}

enum class GlesShader {
    Vertex, BasicVertex, Clip, NoClip, SingleClip, SingleNoClip, Compact, CompactAlpha, CompactVertex
};

#if defined(Q_OS_ANDROID)
constexpr char glesVertexPack[] =
    "AAAT4XicrVjrb9s2EGcfGwZ3GIpuCPaRwIBBSjzPsuXGRdCi2IpixbAtaJt8NRSZTtjIkqaH43jt5/3Z292RomhZtdOHACUS"
    "dY/f/e7II80Y6zB13YJ7j2VMsJAl8H/KXrAY/gq2hC8PUOQ/fbGW60u4v2ILNmEl/GXsNtx3tinskXAOHmbsmAXgMWBzeFeq"
    "X2xT/U6rhgAuhvsYAKPiHQxjt8+QRUyydCO+27t9XoIiKh0DXAlwGfsW7rvbFL/RPhPwiryC+C4uMRX32Sl4EOyKnbAz4HSm"
    "+VVjjP3W0LlNGFNwkLA3lMQCZBNAy9g9LfPUkr9fPTwAJQkcCMD3Cp5W8KTMPSWXWy7ke498IhcvrdLBbDg6vE6b6vcgUkDG"
    "C1B6n+K9NsU9ijABxfepfb0N8q4Lqd9nmLX6Ha+71jvctx7W3+7/+8NCZLlMYj70+lzknU5eZGVY8ONMzjv/dDhcCxH6PBNh"
    "cVS/louXZqCUccHDJEoy6z0vgkK8iKdiaQ1eynj6uhqZRUlQ8JVlVCyLLDjqvDsyKP5MpuIVWtJQ5kHh8+Usyea2jSQNQllc"
    "22gimTadZ0lS6DHLw6kUVydn5cx2kGbJG4gOWDHgBjyVSxG9kiuh1MtYIgyjzxfwAONRcJ2UhXMGkcr4nD/mXt/llfCFPL9I"
    "eZkH8zQS2eAZeJJzIDLJpvlRi6q3RZUI3qI72KKLVBjVSjdKwgBjBmWALGPNGolp3jYlhy6HEcXQYlIu2mRGLuQJ01QL5tPZ"
    "cZAF87xN3jM2hygailgcJ62SA8syoV1MrMxvyvu2vIaCNYnF3ibfN0h8NK1KvCNJUxEDwCQKO+ReouNuNQEyORWurqtMFGUW"
    "c1J14LPjkCz/kQ9Go9Ll+5V8l+NX9fHJEz4uXRcKrtNBiByqnbBa3ioHNJIip4BbNkqfxiceMlCqYRVDMJ1mIs9hvBENKXQr"
    "PVebIh5ghohMBhEoFQKmxHNRhBeOVchdY/ZAxzvoApN4N+c62EB8v8gif508x7ns3NTmsLKpjWqCDTsfYJOsdD8aiWeQdA05"
    "vaX1fG09rzb9mG9XYIBoURmnpQgzrjz/EUCBLJ3NuVzhWktpo+7QloO8b+Mma+MFMH2oXgszn2Jl8Fms1PWiJ5RpLcQxPX38"
    "tBp98rSisXx9UtlL/GZE/vqsUq6V6QHY0eJrs8PE7GzU1bovbaZlViicvaWrhXIsb/20ahYutJnPtVTVgd2EUx3vRpRW46uD"
    "JNBqVxPDTuLyV1znFe6wMY+UwEkMXdVfjp1Q6yZyClNMxs56iLBqUCsyoJtbkooEI6m+0VqfwrhZ70nQbaUp7TW3WnVl59qG"
    "ynmj7GozyGres/ZHZieEY4o6bYlSWhNndkcQXSwyEKLSpG2Zcx5NTkUG9fziGfQ5DypmcxxanOfaiP4ug+nvUBQUmd4v6i6p"
    "y2HGHbhqOdgGQAN9+5avjR1C49wYHLcNen0YJdMqd3jtCodgV/F4/Ce+EWwV1Dv6e5YkEZBZAr0Yme3+YWnROBkcDuswtUIT"
    "HAoRPbgn7y2vbUciykW7OEXS7/XXcJHTJJPnErc7tXcNZuzfAMzYf5/1VjAk3oqdnOLuKyIsIHjAHZ2J/UpldeXuxKROBfMg"
    "U2F5vRH/GV6XTtqj/opdGLD2vb66/EP/0aE/8ob90XD8yO/7g0cPx4cj7QgvhergMZaeQTSAcCH1qtXBM+7ilNM1FrYAxR0z"
    "TSy0DkVkYgRL/Z4NwNoy1/RVcjs4117mEglQBzdgHta/6mV11dUVv8WjYm4jYz6vN+i7ojXSf1UVZ60v+9yBtkLnlX3V5lVd"
    "Uqq6nAiu0VVOceWyLB5wZ6tJYlpbxGp1d9Wr5efGhi2omqaJZQaPNU71TnkwL1VpW6cYWpkbp9n6zIL7Zyo/s1R2615i77ZT"
    "5RqOqL36cIuHjrXcgVRvRcle4YRDROoDLG5Vv8XPlbzVQtSCZP0IoI9LiNBqqlqYzjs9c2yHFoo/U2AHtX/P+B/lRZEy";

constexpr char glesBasicVertexPack[] =
    "AAAO4nicrVddb9s2FGWzDhicYSiKIdgjgQGDlBlC7DhDgWBF0RXF8rAhaJq8GopMJ2xlSaAkx3GxX7cftp1LUhQtq866VoAc"
    "6vKe+3F4Sd4wxgbMPI/wHjDFBEtYjr8zdsYy/Aq2wsxTUvnHPqzn+RrvN2zJpqzGL2N7eL/aBfheK5fwJuBHsHN4LQlEsewC"
    "HmhgwlImWbEV5N7DPhcsZhUgCgZimDHAx7uA31mfOdSJHKg/RAjx+YRdwYdgd+ySXYOYuSXJyBj7vYPZ0zEWcJCzd3olKujm"
    "SJGxfavzwtN/0gyeAiTBgUB8FxitMTLmXmiXOx7i+0D7lGDmjbf+tBqBTW/QB/0BKpUl82PA/T7ggc4wB/BjsG93hfzQQ9Qf"
    "Mlq19puex9433ke/tHP7f/+4FKqUecaPR0dclINBWak6qfi5kovBhwHHsxTJhCuRVKftZ7184wS1zCqe5GmuvO+yiitxls3E"
    "yhO+l9nsbSOZp3lc8bVnVKwqFZ8O/jp1UfyZz8QFWbKhLOJqwlfzXC18G3kRJ7K696NJZdF1rvK8sjLPw5UUd5fX9dx3UKj8"
    "HbIDKy64MS/kSqQXci0MvM4kheHwfIkB5Gl8n9dVcI1MZXbDf+Wjo5A3yrfy5rbgdRkvilSo8St4kgsQmatZedoDHe2AaoJ3"
    "YMc7sESFgzbYNE9iyhlghCwzy5pWs7xtax6HHBLD0HJaL/t0Rk7nGDplIjJxnpd9moh5ntKCQl17X069ldzWn2zrYwGFknHa"
    "p37kApmQZVOxA6mDN3kiLknKgbYmye+wqWclZyK0ZaJEVauMa2iA6SDQuvwnPj45qUN+2OgPOc2ayefP+bM6DFE/gwFtL47i"
    "ndHA89Y40JIiVvECcctOJWv5dEQE1EZscohnMyXKEvJONhowbHChNaV5aPgCqBKo8NeiSm4Dry6HzuzPNt/xEEzS2926sEEf"
    "wVHUzFmeXJIvZVW+zV/Trg0ecEcOQkP+J6BckKMmSPw0OUYrb3zvjdfbftzcHQzo7MzC6QOCFs54/iPGOq+C7R3WxLWxMp3y"
    "IVuBZmxHlqqPF8T0qbgeZj7HyviLWDlurRh63YGvOdaj/787Tj57d2hZubk3/IN3O6PJ5uYwro3pMexY9Y3d4XIOtupq05c1"
    "07MrTJzRKrRKJZW3Ha27hYvD/0udOG1i/4VTm+9Wlt511Capgza9Rob7/f1vdFybuJPOPjIKlxnuusnqWZBYbC5n2GIyCzZT"
    "xKmhLxQXdLdRaEhwmmZOH9kF5O7Y1ophL01F1G2A2sourQ2z5p2ya80Qq2XkdS2uPyGZoc5a0kvaEud6FmSXCWWO5XGgm6Xg"
    "Jp1eCYV6PnuF62qEitmW46Yahf7x3lzaxFnr/JAHqDndYhyaM6CIqE+MVvfYD4H1fsitdE1HKe6GIR/hgmjMo2mA1QXKoIhM"
    "Vwk4yqD5WN8NbR4O4UVDTUXQfGug+7hz+q6H0Ix2esO2ZdDLttGimjPAOEJ7F7WNId3wrpEhVWhFa21hTRmTfzMBXptdQdON"
    "vrfQxxrmNdC2N4HYL32rrJuLyLW8KHRq8anO/f8F/gVDiEN3";

constexpr char glesClipPack[] =
    "AAAPdHicnVdbb9s2FGa2Fis8oCiGoc8sBgTSani62ElcL8HW9GEF9hBgj0VgMBKVCJUlQxcn7uB/1v/WnUPKEnWhDY2AApP8"
    "zne+c0geMoSQESHkGXzP4fuZbMiSZMQjnMTw3ZAEeoR8D9/Jt7KRnvZaGHokIiFZk49g7IP5E8z8BN93h0ylzxVhJAeTFAgY"
    "0EjDZ4cMX5Y+E4AnYCjDIIdMXgiTAv6CKIzrEPhEiAiAmZF7cj3Ej0rxEkxlWt6D50CMeK0RbM9bdi8ghZgTBr//bM21gsIv"
    "heR5AC/VQXvVn4EQFmdDrBL46hjQLoH0GNAtgZYO+BoCZkJnDDrbe+QPRXmL/7Pw4JfAD3og8vtCAAL/Oga0S+DfOuANkek+"
    "ESHlQm0OS4Yx4LEwyvX/oWUnl+9/tNLZyRmp1vnHr79seJqFSUxd26I8G61T7oVi4CG8f1jTIEpYvugMhzEMjrI8LbycXkfh"
    "evTviELbcG9KAQuzVTeMN1azaze7ruwWQErXLOVx/jH2+ZMy+jmM/QbIt5pdYNyBoIhtkyI37gAexvf0ks7GNMv9qWuZoIr5"
    "SRxt6V0RBDwVqt8XQSkce9RnOft0C1TUk5N9lOcmLeIwSNJVmYuMrdYRT50PNOdPeZHy7NPFbW0ZJR7LMXOX1DYhXAzbpZtl"
    "5vGY3yTZogfomJB4liNaRLhZoqAyK104RAcjMp9Byu6vkyhJ+4DTDu+K5TwNWaShlXKnKEDH6e5RDqCKDQQuLGRW/omS3BCu"
    "Mvg1lrBiY5ZZzx7D3HugBk6aYkSOY/NYxqlVvKsG6ilsKYdUx/uUG1XqrdsxOlhU4F2T0R7MaB9hdAYzOkcY3cGM7hHG6WDG"
    "6RHG2WDG2RHGs8GMZ3pGnwesiPKhjOf9jLvRDrZ1Evp0xcLYMOtq59D9OYajUB/qydOW/ibmDWXwi6lUrRBPszBSzjbOilKE"
    "Y7ILlYYaaHBfsNTHY7nAPhq/gRPtzKfzs3NnPitMenpKDYn6nbqOuZAmb992jhaQT7BKA1tZ6Sai9gna20ldwCs0FnENuq7v"
    "KtrWo+0u2tWj3RZauSE0Rp07pLLFe0RjVF8xiidfF3N9A6loXczygtqjxa5Ziw1T3wH7yTCghiIV7ozC1OxhcY+sE9wal6Jj"
    "7OnG1J5YyibGJh2KHelDTa4WFXbq41jSmGOqTtnqlLnfzirCbSD6juFdkkR0aV9MwfcajwXszGr3TZTlKYFzt5mKN2irSwDC"
    "S95tg3fbJ4VHGT9MhL70QTiW09E2d7XaAF7FfKVo+zJUmyRqpqajze5oAzO9Ntup8qZqexysTRA1U7NrCEGITocfZh7Up15T"
    "5Xh3z/Oufj4uHedcDqI3o37Q0FPqzLAowhmyinYFRDNZe+Wzpmatwq3B+4cpW4GJ6uLqil5g2aX2rGifb4QvbeEDH0Utx8rr"
    "SCDHewOT/tqnqnrViXRjyHAh4X8WeB+pj/z/AKfaka0=";

constexpr char glesNoClipPack[] =
    "AAAHS3iclVVLa9tAEB6nDQ06lFJKzwOFIBUfLPmRtMa5pJfcAoVeSjBbeWUvrLRCq1Vdin97O1rJjziyhQZGLKPv++bBjgQA"
    "DgC8Jr8k/wAFzCEGBjlwyEDQSVL8fYn5Vxs02FtLDEERXBGxkoRzlCtLMfQEuCB/dQ5cFaYpA4eE/JGy6JJE3jtH/FgXJqmX"
    "FB6IvCD6uu7p4hy1Z0ERdcNgCfddejuWeWfnuaanIQFuS3dr8psG/FWb6KlE5L1JfSa7/PGp4JkWKsGhP0CunTTjobCBlViu"
    "UoykYvn0RVgkFHQk+6NM7v4SyUIkS5zhjYcmEZHK4hqnWZxKngXfMOfr3GRc/7x92jOlClleqs5w4CFFsODhCKOMLe+VVNm0"
    "ATjyqCiWUwloqAws5jHLeSaYbEKTLAGtajEPT2kOt6iAUKZogvhbyJAgOuQJf1S6CRi8qC+UIn1IFnxNjdtKqql8lyp3LUTT"
    "qV+lN4Xn/HWQTP8WebhCt3zp2UgVLy1kmuPAfN0F9q9KyziNOtmO3N2NfvDULxNMd+DNc0W/s6Lfohh0VgxaFIedFYctiqPO"
    "iqMWxXFnxXGL4qSz4uS04oJHzMi8q+JNs+LG2dC1VmKBMROJu72+9qLPv0wquIjQdfebitcYjMfGwxltqDm+3cSiPdqt6z4V"
    "l5ofYe3+pCxjMVEOM9zd4S0luEZ/bPYl2x2z8Llvc5TL/jzvwXJaYH+L9/BzU1G7jxVxbb80jvIfUE7j8PP7H59Hy/E=";

constexpr char glesSingleClipPack[] =
    "AAAM63icnVbfb9s2EGa2Fuv8UBTD0GcWBQJpNTzJspUEXoKt6cMK7CHAHovAYCTKJSpLhn417pC/fbsjKYmSLAcZARki+d3d"
    "dx/vRBNCJoSQZ/A8h+dnUpE1yUlAOEnguSEpzAj5Hp6Tf/UgB8ZraRiQmAiyIx/BOATze9j5CZ7vjpmqmFvCSAEmGThg4EYZ"
    "Pjtm+FLHTAGegqFKgxwzeSFNSvgFUpjXMfCJJBGBZ0Y25PopcUwXL8FUyfIeIkdyJeit4Hjes3sBEqImDN7/6O31ksInA/EC"
    "gGt2MF4dVkDA4VTE0cBXjwFdDaSPAT0NdMaAryFhJnkmwLNfI78bzHv+v8gIoQZ+GAei/1ASQOCfjwFdDfxrDHhDlNwnMqVC"
    "si3gyDAHbAtLn/8PPTt1fP9j6GAnPmnO+UfvbcWzXKQJ9VyH8nyyy3gg5MJnsfm8o1GcsmI1WBYJLE7yIiuDgl7HYjf5Z0Jh"
    "VDxYUMDCbjMVSeV0p2536qlpCU7pjmU8KT4mIb83Vr+IJOyAQqc7BY8PQChm+7QsrDuAi2RDL+lySvMiXHiODaxYmCbxnt6V"
    "UcQzyfp9GWniOKMhK9inW3BFA7V5yOWZTctERGm21VrkbLuLeTb/QAt+X5QZzz+d37aWcRqwApW7pK4N6WLaHq3WecATfpPm"
    "qwPAuQ3CswLRMsNqjYS0KkM4ZAcrSs8oY5vrNE6zQ8DFwO+WFTwTLB5xq+gukMCYT69GzQFVVpC4tFCq/B2nhSVD5fA2VbCy"
    "srXqGQe9klo3q9HPuZ0iCk4CvKUipFsmEstui2xOa/mAQavl7H5Pf5X7lrH4zTaKRaCI0siQtKkAXFNTOGBqocGmZFmIaqxw"
    "jsZvQMj5xeLCP5tfLEubnp5SS6F+o97cXimTd+9s6UhxxoHOZ9gc4E0X2EyWnHR7O2v7pkFj74yg27Yy0e442h2ivXG010Mb"
    "jTliNGjdxhbbd8So7WwjUjiWc9v4JnosZ/VdqNGyanayYNrWqzdFRC2DKrRqaTeb7QlqPx74wdK4lBOrdjel7syxVx20Cigr"
    "MoRWaA4VKvXrVLmxp9Tccs0tuy5nE+F1EG28h+btLk1juna9c4i9w7aAymyqb2YcjwYuzrpSvEHbMQEQrv3uO373h6jwOOfH"
    "HWGsI0ks/QG3xdk4t6Xf5HxlcPv2ZG7SUVeaATd/yG3pj3Pz/UY3k9vXJ3PzFTdTmocOEYSM8QhFHsD36aCp0d7Dfn5ob+21"
    "e65bC6NZ7T1CT+l8iR9F6CGn7H8B0Ux9e9Vt0npt0m3B9f8BtgUTM8TVFT3Hzy51l2W/vxG+VjHwLuoFNi4liZzWBjb95RCr"
    "5jKVcmPKcCHhHzq8j8z/Vv8B8Rnz8Q==";

constexpr char glesSingleNoClipPack[] =
    "AAAEwniclZNLa9tAFIWv05YGLUoppesLhSAVL/xsA8bZpJvsAl2WIKbyyBkYacRII1xKfmJ+U3s0khw3UVw6cIfx5Tv3cZCJ"
    "KCCil4hXiPdUU0wZCapIkiWFl0b+XcP87g4NnDdemJABbiBsS9IxyamXONxEJ4gXx+B2sBIdJOWIa3QpGxFidEz4oRtMY5eC"
    "riDeQL7rdjo5Jh15KMU2grZ0+T+7PS7z1vu5w+1QQPrRw078eoA//VfR5xohRp+7d7Pf/cda2lKZnOfTCcsyKKxMlE/cqu1t"
    "wak2olo9SascyUCLn8ZV4Q+Vb1S+5TV/idjlKjU267hSZIWWdvaVK7mrnJXl9/ObB6U2iaiaqmueRIwM1zJZcGrF9tJoY1cD"
    "4CLCUKLCCOwwBtdxJippldBDNMoC9FXrOHmu5rynZqBcPYRMe2QOpExkLq9NOQTOnsyXaFVc5Ru5w+J+ktaVb9pUoUdKvMZt"
    "e1dHwa+AcayEX3nvW7j3b3IzbqhVcIdqRm04EyoPe5WvHy/mK/9LpRyGDwbxGc+WSxfxGsa4yCOtrDlQYfy9S03qzt9Sl/IR"
    "68cuhBUZJIcdLi74HA3OeLp0qz3uV/N4PPU9Go//7nvgiQfHPR/xp6Gh9t8ItH5f2NH89Ro3Dr/6P3FHLuc=";

constexpr char glesCompactPack[] =
    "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";

constexpr char glesCompactAlphaPack[] =
    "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";

constexpr char glesCompactVertexPack[] =
    "AAAQnnicrVfrb9s2EGea7gG1GIqtK/aRwIBByhzPbycwWhRFUSzfjLTJ10CR6ISNLBl6+LX2H90/s90dKYmyZSfBRoCGdLrf"
    "7x48HmnGmMXUOID5I5uxmEk2ZWcsZD4TbElSGP/owWrG9zTn7Ipl8MvYE5iH+wCvSDkBCxM2Zi7YdMFmoqHf7IO+JOgdOIkO"
    "jrW7jP0E8+k+4A8EREs+QCSqw/z2fjcxCSkB3wEsJTd/hvnd/dY8FrEAZqyt7c3iS50UDyyGMMcARFuHMA/ud9MDSxLWb3Pl"
    "nuyD4qK/YJcAFGzBLtg1rOCEqdVUMsb+3MA8IV+xUCL2GXQ8yImE5xDkz7TOW0P/Rf6A1SXBLwGefoSnNTwpurdMFdHOcUhh"
    "5sV5TlYxrT5lyNbhWXXQX0AlhcVLAbQL+KwO+IoijAC4C/Z8n8v3DUz9EcNKKd9xPDXeYR4Mym/P//51LuJERiHvtltcJJaV"
    "pHHmpfxSisXFdTax/rI4jKmb9vgsjj4LLwXtEQnnwuvwmVyK4KNci5H1dWRZWSgnUTwt8HwODyAP3FWUpfa1DH0Z3vDXvN1y"
    "eK58K29uZzxL3OksEHHnPViS03PhRbGfjGqg7T3QJHVTsQfb2YONoygtoDk2iDwXYwYwuCxDnskwJQ/PQl8sRzV6XYeDROVn"
    "fpXN63T6Dp8EbmoqJv5k7MbuNKnT7xn6mQbcQVhjcKROf1Dl74F67PpS1ukON7hRWSzT2H0n01pnWo7J60VBFNeptQu1Lobn"
    "iVCMo1rCjukB5hdYAznTGbYkBRzT0gCDRJRNehI1GgoDpSt94eiSjUWaxSEnqA2fbZt0+W+80+9nDj/K9Rscv6qPb97wk8xx"
    "oJYti2o+Fq7/KXbDBCvG3qqY1L0OREMZ4a7vxyJJNhxAGhszRQ5jRj9FH4LITe1UwNb5IFLv1tY8mqEBCXbAr8eh+O862Dbi"
    "/yNH53/g6JYcKqPzSPqQDxnaeY7UXsKihyIw9lT121UbN0CmxCrXqAvCjZIg7UYOcoo2hesITe013xOE0XMaRE+eGxTZ/Pzx"
    "JDWLoqMjTigOEUs3ANYHsRTLYpIUW/WhLN0qS0lSE1xB7mytSgfU8wCaq63PXexylUWj3rxj1a46+bp1K8GRbCMys8c3NGse"
    "W68am64WIu4BCymPyjMNe1BQbHDyzdzwVUuaZjsTfaxecrS53vo42C5ekg93ZaKfWxo4hqd4OO121Di6cvSwkgI45yGDgFNp"
    "ugmuLkly9h46IhSnKYAuaGyeDgfaUMSAJahiMpOA55BZC2vdZLX9CbdhKCVo9dB7v3zhxfsQ+m1FcLIpaLdAQlSqaeCoujSh"
    "UlWONVew/ErQ5sc67uYy33dfy5KnA6n0MTc3yDaNERuEF99IOtaaff4HvC7V5miuodyarVa7pUZv2Dsd9vrtbqvfPTnttXqd"
    "08HJsK/tF0mlygM2W4dyRD2quV44UMuQr0LcacJxe6wCbcMzHl3KF4OSYkG2apkccXujwo9UNydbyxV53uBES3YfCCepBrcI"
    "bEQHNx7wRMV3zG0dFkBbzUoWyguP2gmllrlUIkjExnrkwT4uVgxvK9dmArZCmMqlrbo+pUo/rhcNXX47g1F1sVxVSq64rmGX"
    "pdUsN0wjbx/5vtK3NVJFq7nU7PXGFU19pIsYQsKZ691dhJCD3vKkNLPE0tls8FuG83ua2lxdm94pAeppUWgWV7Sy/a2MI2Wm"
    "2xoSwb+AZvn/AS9f5ebL9aBvbJ8/hfMLdL5QXSgodK1xaSX/SpcN/OeDdw3zL9K/qXyg2w==";
#endif

QShader loadGlesShader(GlesShader shader)
{
#if defined(Q_OS_ANDROID)
    constexpr std::array<QByteArrayView, 9> packs{
        glesVertexPack, glesBasicVertexPack, glesClipPack, glesNoClipPack,
        glesSingleClipPack, glesSingleNoClipPack, glesCompactPack, glesCompactAlphaPack,
        glesCompactVertexPack
    };
    thread_local std::array<QShader, packs.size()> cache;
    QShader &cached = cache[size_t(shader)];
    if (!cached.isValid())
        cached = QShader::fromSerialized(QByteArray::fromBase64(packs[size_t(shader)].toByteArray()));
    return cached;
#else
    Q_UNUSED(shader);
    return {};
#endif
}

#if defined(Q_OS_ANDROID)
constexpr char vulkanVertexBase64[] =
    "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";
constexpr char vulkanFragmentBase64[] =
    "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"
    "vzn27rAds/B/d3ejjw==";

QByteArray decodeVulkanSpirv(const char *base64, QByteArrayView sha)
{
    const QByteArray spirv = qUncompress(QByteArray::fromBase64(base64));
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
            "d8efd7b3e283620d8a0526588a9d243e0be3505f4bdb05fcc30617d288f96a29");
        spirv = decoded;
    } else if (!vertex && sha == "ab8b3626258e6956c5d118bc7ef37c515c9978a5648b1291696bbe3d84d77f69") {
        static const QByteArray decoded = decodeVulkanSpirv(vulkanFragmentBase64,
            "4e12615de79a0466fa8695b88c1d919cb53488c5620227b8c51b3b9223e801dc");
        spirv = decoded;
    }
    if (spirv.isEmpty())
        return {};
    code.setShader(spirv);
    shader.setShader(key, code);
    return shader;
}
#endif

#if defined(Q_OS_ANDROID)
struct OpaqueInterior {
    quint32 index;
    int axis = -2;
    float start = 0;
    float size = 0;
};
#endif

struct GlesVertexRecords {
#if defined(Q_OS_ANDROID)
    std::vector<OpaqueInterior> interiors;
#endif
    std::unique_ptr<QRhiTexture> prims;
    std::unique_ptr<QRhiTexture> states;
    std::unique_ptr<QRhiTexture> roots;
    std::unique_ptr<QRhiSampler> sampler;
    using PipelineSet = std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4>;
    struct {
        PipelineSet standard, compact;
        PipelineSet basic, singleSampler;
        PipelineSet scissor, singleSamplerScissor;
    } pipelines;
    unsigned requiredPipelines = 0;
    bool sceneIsBasic = false;
    bool opaqueIsBasic = false;
    bool usesOnlyFirstSampler = false;
    bool usesScissor = false;
    bool clipIndicesMasked = false;
    QBitArray shaderClipRuns;
    QBitArray shaderClipStates;
    bool basicProgramsFailed = false;
    bool sceneIsCompact = false;
    bool compactProgramsFailed = false;
    bool storageStale = false;

    void classifyMaterials(std::span<const quint32> order, std::span<const PrimRecord> prims,
                           std::span<const quint8> opaque)
    {
        opaqueIsBasic = !basicProgramsFailed;
        bool basic = opaqueIsBasic;
        bool compact = !compactProgramsFailed;
        bool single = true;
        for (const quint32 index : order) {
            if (!basic && !compact)
                break;
            const quint32 kindTex = prims[index].kindTex;
            const auto kind = MaterialKind(kindTex & 0xffu);
            const bool simple = kind == MaterialKind::FlatColor || kind == MaterialKind::Texture;
            basic &= simple;
            opaqueIsBasic &= simple || !opaque[index];
            switch (kind) {
            case MaterialKind::FlatColor:
            case MaterialKind::RoundedRect:
            case MaterialKind::Slow:
                break;
            case MaterialKind::Texture:
                single &= (kindTex & 0xf00u) == 0;
                [[fallthrough]];
            case MaterialKind::AtlasTexture:
            case MaterialKind::SdfText:
            case MaterialKind::SdfTextOutline:
            case MaterialKind::SdfTextShifted:
                compact &= ((kindTex >> 8) & 0xfu) < shaderTextureCount;
                break;
            default:
                compact = false;
            }
        }
        sceneIsBasic = basic;
        usesOnlyFirstSampler = basic && single;
        sceneIsCompact = !basic && compact;
    }

    PipelineSet &activePipelines()
    {
        if (!sceneIsBasic)
            return sceneIsCompact ? pipelines.compact : pipelines.standard;
        if (usesScissor)
            return usesOnlyFirstSampler ? pipelines.singleSamplerScissor : pipelines.scissor;
        return usesOnlyFirstSampler ? pipelines.singleSampler : pipelines.basic;
    }
};

thread_local std::unordered_map<const Renderer *, GlesVertexRecords> glesRecords;

struct DeferredQuadPipelines {
#if defined(Q_OS_ANDROID)
    std::vector<OpaqueInterior> interiors;
#endif
    quint64 arenaRequired = 0;
    unsigned required = 0;
    unsigned subpixelRequired = 0;
    bool simpleOpaque = false;
    bool eligible = false;
    bool failed = false;
    bool active = false;
    bool resolved = false;
};

thread_local std::unordered_map<const Renderer *, DeferredQuadPipelines> deferredQuadPipelines;

bool canDeferQuadPipelines(const QRhi *rhi)
{
    switch (rhi->backend()) {
    case QRhi::OpenGLES2:
    case QRhi::Vulkan:
    case QRhi::D3D11:
    case QRhi::D3D12:
        return true;
    default:
        return false;
    }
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
    quint64 passKey;
    bool vertexClipping;
    bool curveUnified;
    bool arenaIcb;
    bool red;

    QShader shader(QLatin1StringView name, QLatin1StringView suffix) const
    {
        return QSGMaterialShaderPrivate::loadShader(
            QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/") + name
            + (shared->bindlessLayout ? QLatin1StringView("_bindless") : QLatin1StringView()) + suffix);
    }

    static constexpr QLatin1StringView uberquadFragmentSuffixes[2][2][2] = {
        {{QLatin1StringView("_a.frag.qsb"), QLatin1StringView(".frag.qsb")},
         {QLatin1StringView("_noclip_a.frag.qsb"), QLatin1StringView("_noclip.frag.qsb")}},
        {{QLatin1StringView("_subpixel_a.frag.qsb"), QLatin1StringView("_subpixel.frag.qsb")},
         {QLatin1StringView("_subpixel_noclip_a.frag.qsb"), QLatin1StringView("_subpixel_noclip.frag.qsb")}}};

    QShader quadFragment(bool noClip, bool subpixel) const
    {
        return shader(QLatin1StringView("uberquad"), uberquadFragmentSuffixes[subpixel][noClip][red]);
    }

    QRhiGraphicsPipeline *create(const QShader &vertex, const QShader &fragment,
                                 const QRhiVertexInputLayout &layout,
                                 QRhiGraphicsPipeline::Topology topology, bool opaque,
                                 bool subpixel = false, QRhiGraphicsPipeline::Flags flags = {}) const
    {
        if (!vertex.isValid() || !fragment.isValid())
            return nullptr;
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = !opaque;
        if (subpixel)
            blend.dstColor = QRhiGraphicsPipeline::OneMinusSrc1Color;

        const auto build = [&](const QShader &vs, const QShader &fs) {
            auto pipeline = std::unique_ptr<QRhiGraphicsPipeline>(rhi->newGraphicsPipeline());
            pipeline->setFlags(flags);
            pipeline->setTopology(topology);
            pipeline->setDepthTest(true);
            pipeline->setDepthWrite(opaque);
            pipeline->setDepthOp(QRhiGraphicsPipeline::Less);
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
                if (auto *pipeline = build(vs.isValid() ? vs : vertex, fs.isValid() ? fs : fragment))
                    return pipeline;
            }
        }
#endif
        return build(vertex, fragment);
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
        const auto found = shared->quadPipelines.constFind(key);
        if (found != shared->quadPipelines.constEnd())
            return found.value();

        const auto vertex = shader(QLatin1StringView("uberquad"), subpixel
                ? (vertexClipping ? QLatin1StringView("_subpixel.vert.qsb") : QLatin1StringView("_subpixel_fragclip.vert.qsb"))
                : (vertexClipping ? QLatin1StringView(".vert.qsb") : QLatin1StringView("_fragclip.vert.qsb")));
        const auto fragment = quadFragment(noClip, subpixel);
        QRhiGraphicsPipeline *pipeline = nullptr;
#if defined(Q_OS_WIN) && QT_CONFIG(opengl)
        if (simpleOpaque || (subpixel && noClip && !shared->bindlessLayout && rhi->backend() == QRhi::OpenGLES2)) {
            const QShader fs = specializedGlFragment(fragment, subpixel);
            if (fs.isValid())
                pipeline = create(vertex, fs, {}, QRhiGraphicsPipeline::TriangleStrip, opaque, subpixel);
        }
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
        if (family == ArenaFamily::CurveFill || family == ArenaFamily::CurveStroke)
            noClip = false;
        const quint64 key = passKey | 2u | (quint64(family) << 2) | (quint64(topology) << 5)
                | (quint64(opaque) << 6) | (noClip ? 0x80u : 0u);
        const auto found = shared->arenaPipelines.constFind(key);
        if (found != shared->arenaPipelines.constEnd())
            return found.value();

        using Attr = QRhiVertexInputAttribute;
        constexpr quint32 f = sizeof(float);
        const Attr instance{1, 7, Attr::UInt, 0};
        QRhiVertexInputLayout layout;
        layout.setBindings({{arenaStrideFor(family)}, {sizeof(quint32), QRhiVertexInputBinding::PerInstance}});
        QLatin1StringView name;
        bool usesQuadFragment = true;
        switch (family) {
        case ArenaFamily::Color:
            name = QLatin1StringView("arenacolor");
            layout.setAttributes({{0, 0, Attr::Float2, 0}, {0, 1, Attr::UNormByte4, 2 * f}, instance});
            break;
        case ArenaFamily::Smooth:
            name = QLatin1StringView("arenasmooth");
            layout.setAttributes({{0, 0, Attr::Float2, 0}, {0, 1, Attr::UNormByte4, 2 * f},
                                  {0, 2, Attr::Float2, 3 * f}, instance});
            break;
        case ArenaFamily::SmoothTexture:
            name = QLatin1StringView("arenasmoothtexture");
            layout.setAttributes({{0, 0, Attr::Float2, 0}, {0, 1, Attr::Float2, 2 * f},
                                  {0, 2, Attr::Float2, 4 * f}, {0, 3, Attr::Float2, 6 * f}, instance});
            break;
        case ArenaFamily::CurveFill:
            usesQuadFragment = false;
            if (curveUnified) {
                name = QLatin1StringView("arenacurve");
                layout.setAttributes({{0, 0, Attr::Float4, 0}, {0, 1, Attr::Float4, 4 * f},
                                      {0, 2, Attr::Float3, 8 * f}, instance});
            } else {
                name = QLatin1StringView("arenacurvefill");
                layout.setAttributes({{0, 0, Attr::Float2, 0}, {0, 1, Attr::Float3, 2 * f},
                                      {0, 2, Attr::Float4, 5 * f}, {0, 3, Attr::Float2, 9 * f}, instance});
            }
            break;
        case ArenaFamily::CurveStroke:
            name = QLatin1StringView("arenastroke");
            usesQuadFragment = false;
            layout.setAttributes({{0, 0, Attr::Float2, 0}, {0, 1, Attr::Float2, 2 * f},
                                  {0, 2, Attr::Float2, 4 * f}, {0, 3, Attr::Float2, 6 * f},
                                  {0, 4, Attr::Float3, 8 * f}, instance});
            break;
        }

        const auto vertex = shader(name, QLatin1StringView(".vert.qsb"));
        const auto fragment = usesQuadFragment ? quadFragment(noClip, false)
                                                : shader(name, QLatin1StringView(".frag.qsb"));
        const auto flags = arenaIcb ? QRhiGraphicsPipeline::Flags(QRhiGraphicsPipeline::UsesIndirectDraws)
                                    : QRhiGraphicsPipeline::Flags{};
        auto *pipeline = create(vertex, fragment, layout,
            topology == 0 ? QRhiGraphicsPipeline::TriangleStrip : QRhiGraphicsPipeline::Triangles,
            opaque, false, flags);
        if (pipeline) {
            shared->arenaPipelines.insert(key, pipeline);
            qCDebug(lcGpuRenderer, "created arena pipeline on demand (family=%u topology=%u opaque=%d noclip=%d)",
                    unsigned(family), topology, opaque, noClip);
        }
        return pipeline;
    }
};

bool usesGlesRecords(const QRhi *rhi)
{
#if defined(Q_OS_ANDROID)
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
        if (!rhi || !usesGlesRecords(rhi) || !rhi->isFeatureSupported(QRhi::PipelineCacheDataLoadSave))
            return false;
        const auto *handles = static_cast<const QRhiGles2NativeHandles *>(rhi->nativeHandles());
        const auto *context = handles ? handles->context : nullptr;
        return context && context->isOpenGLES() && context->format().version() >= std::pair{3, 1};
    }

    void compileGles(QOffscreenSurface *surface, const QSurfaceFormat &format)
    {
        QRhiGles2InitParams params;
        params.fallbackSurface = surface;
        params.format = format;
        const std::unique_ptr<QRhi> rhi(QRhi::create(QRhi::OpenGLES2, &params, QRhi::EnablePipelineCacheDataSave));
        if (!compatibleGles(rhi.get()) || !Renderer::isSupported(rhi.get(), QSGRendererInterface::RenderMode2D))
            return;
        red = rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed);
        const auto vs = loadGlesShader(GlesShader::CompactVertex);
        const auto fs = loadGlesShader(red ? GlesShader::Compact : GlesShader::CompactAlpha);
        compile(rhi.get(), vs, fs);
    }
#endif

#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
    void compileVulkan()
    {
        QVulkanInstance instance;
        instance.setFlags(QVulkanInstance::NoDebugOutputRedirect);
        instance.setExtensions(QRhiVulkanInitParams::preferredInstanceExtensions());
        if (!instance.create())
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
                QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad.vert.qsb")), true);
        const auto fs = optimizedVulkanShader(QSGMaterialShaderPrivate::loadShader(
                QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad_noclip.frag.qsb")), false);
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
            pipeline->setDepthTest(true);
            pipeline->setDepthOp(QRhiGraphicsPipeline::Less);
            QRhiGraphicsPipeline::TargetBlend blend;
            blend.enable = true;
            pipeline->setTargetBlends({blend});
        } else {
            pipeline->setVertexInputLayout(glesQuadLayout());
        }
        setPipelineShaders(pipeline.get(), vs, fs);
        pipeline->setShaderResourceBindings(srb.get());
        pipeline->setRenderPassDescriptor(pass.get());
        if (!pipeline->create())
            return;
        if (!vk) {
            const auto basicVertex = loadGlesShader(GlesShader::BasicVertex);
            const auto basicFragment = loadGlesShader(GlesShader::NoClip);
            if (basicVertex.isValid() && basicFragment.isValid()) {
                setPipelineShaders(pipeline.get(), basicVertex, basicFragment);
                pipeline->create();
            }
        }
        binary = rhi->pipelineCacheData();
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

class GpuStartup final : public QObject
{
public:
    explicit GpuStartup(QCoreApplication *app) : QObject(app)
    {
        app->installEventFilter(this);
        QMetaObject::invokeMethod(this, [this] {
            if (!worker) {
                parent()->removeEventFilter(this);
                deleteLater();
            }
        }, Qt::QueuedConnection);
    }

    ~GpuStartup() override
    {
        if (worker)
            worker->wait();
    }

private:
    bool eventFilter(QObject *obj, QEvent *event) override
    {
        if (event->type() != QEvent::ChildAdded || !qobject_cast<QQmlEngine *>(obj))
            return false;
        parent()->removeEventFilter(this);
        if (!qobject_cast<QGuiApplication *>(parent()) || QCoreApplication::startingUp()
                || qgetenv("QSG_RENDERER") != "gpu"
                || !qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER"))
            return false;

        const auto backend = QSGRhiSupport::instance_internal()->rhiBackend();
        const bool vk = backend == QRhi::Vulkan;
        if (!vk && backend != QRhi::OpenGLES2)
            return false;
        const QString cacheDir = QStandardPaths::writableLocation(QStandardPaths::CacheLocation);
        const auto cachePath = cacheDir + QStringLiteral("/qtpipelinecache-")
                + QSysInfo::buildAbi() + (vk ? QStringLiteral("/qqpc_vulkan") : QStringLiteral("/qqpc_opengl"));
        if (!cacheDir.isEmpty() && QFileInfo(cachePath).size() > 0)
            return false;

        if (vk) {
#if QT_CONFIG(vulkan) && __has_include(<vulkan/vulkan.h>)
            worker.reset(QThread::create([program = *startupProgram] {
                program->compileVulkan();
                if (!program->binary.isEmpty())
                    program->readyFor.store(QRhi::Vulkan, std::memory_order_release);
            }));
#else
            return false;
#endif
        } else {
#if QT_CONFIG(opengl)
            auto format = QSurfaceFormat::defaultFormat();
            format.setRenderableType(QSurfaceFormat::OpenGLES);
            format.setVersion(3, 1);
            qCDebug(lcGpuRenderer, "Starting GLES startup program");
            surface.reset(QRhiGles2InitParams::newFallbackSurface(format));
            if (!surface || !surface->isValid())
                return false;

            worker.reset(QThread::create([program = *startupProgram, format = surface->format(),
                                          fallback = surface.get()] {
                program->compileGles(fallback, format);
                if (!program->binary.isEmpty())
                    program->readyFor.store(QRhi::OpenGLES2, std::memory_order_release);
                qCDebug(lcGpuRenderer, "Finished GLES startup program");
            }));
#else
            return false;
#endif
        }
        connect(QCoreApplication::instance(), &QCoreApplication::aboutToQuit, this, [this] {
            worker->wait();
            surface.reset();
        });
        connect(worker.get(), &QThread::finished, this, &QObject::deleteLater);
        worker->start();
        return false;
    }

    std::unique_ptr<QOffscreenSurface> surface;
    std::unique_ptr<QThread> worker;
};

void watchGpuStartup()
{
    if (auto *app = QCoreApplication::instance(); app && QThread::isMainThread())
        new GpuStartup(app);
}
Q_COREAPP_STARTUP_FUNCTION(watchGpuStartup)
#endif

bool usesGlesOrderBuffer(const QRhiBuffer *buffer)
{
    return buffer && buffer->usage().testFlag(QRhiBuffer::VertexBuffer);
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
    const quint32 baseOpaque = quint32((color >> 24) == 255) << 12;
    if ((prim.kindTex & (1u << 12)) != baseOpaque || color != prim.color
            || prim.rect[0] != left || prim.rect[1] != top || prim.rect[2] != w || prim.rect[3] != h) {
        prim.kindTex = (prim.kindTex & ~(1u << 12)) | baseOpaque;
        prim.color = color;
        prim.rect[0] = left;
        prim.rect[1] = top;
        prim.rect[2] = w;
        prim.rect[3] = h;
        dirty.add(index);
    }
    return true;
}

bool ensureRecordTexture(QRhi *rhi, std::unique_ptr<QRhiTexture> &texture,
                         size_t count, int recordBytes, bool &changed)
{
    const int maxSize = rhi->resourceLimit(QRhi::TextureSizeMax);
    const int width = RecordsPerRow * (recordBytes / 16);
    if (width > maxSize || count > size_t(maxSize) * RecordsPerRow)
        return false;
    const int height = qMax(1, int((count + RecordsPerRow - 1) / RecordsPerRow));
    if (texture && texture->pixelSize().height() >= height)
        return true;
    const int oldHeight = texture ? texture->pixelSize().height() : 0;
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
    if (!rhi)
        return false;

    if (renderMode != QSGRendererInterface::RenderMode2D)
        return false;

    if (!rhi->isFeatureSupported(QRhi::Compute) || !rhi->isFeatureSupported(QRhi::Instancing))
        return false;

    const bool gles = usesGlesRecords(rhi);
    if (!gles && (!rhi->isFeatureSupported(QRhi::PushConstants)
            || rhi->resourceLimit(QRhi::MaxPushConstantsSize) < int(sizeof(quint32))))
        return false;

    if (gles && (!qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER")
                 || !rhi->isTextureFormatSupported(QRhiTexture::RGBA32UI)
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
    qDeleteAll(quadPipelines);
    quadPipelines.clear();
    qDeleteAll(arenaPipelines);
    arenaPipelines.clear();
    deleteAndNull(bindlessCullPipeline, cullTable);
    cullTableOwner = nullptr;
    bindlessCullAttempted = false;
    deleteAndNull(layerAtlas);
    qDeleteAll(graphicsTables);
    graphicsTables.clear();
    bindlessSamplers.clear();
    bindlessLayout = nullptr;
    vs = fs = fsNoClip = {};
    subpixelVs = subpixelFs = subpixelFsNoClip = {};
    deleteAndNull(cullFlagsPipeline, cullScanPipeline, cullScatterPipeline);
    qDeleteAll(samplers);
    samplers.clear();
    deleteAndNull(dummyTexture);
    dummyTextureUploaded = false;
    ++generation;
}

Renderer::Renderer(QSGDefaultRenderContext *ctx, QSGRendererInterface::RenderMode renderMode)
    : QSGRenderer(ctx)
    , m_context(ctx)
{
    Q_UNUSED(renderMode);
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
    m_cullEnabled = !gles && qgetenv("QSG_GPU_CULL") != "0"
            && m_rhi->isFeatureSupported(QRhi::DrawIndirect)
            && storageBufferBindings > cullChunkBufferBinding;
    bool thresholdOk = false;
    const quint32 threshold = qgetenv("QSG_GPU_CULL_THRESHOLD").toUInt(&thresholdOk);
    m_cullThreshold = thresholdOk ? threshold : 4096;
    m_arenaMdiEnabled = qgetenv("QSG_GPU_MDI") != "0"
            && m_rhi->isFeatureSupported(QRhi::DrawIndirect)
            && m_rhi->isFeatureSupported(QRhi::BaseInstanceIndirect);
    m_arenaIcbEnabled = m_arenaMdiEnabled && qgetenv("QSG_GPU_MDI_ICB") != "0";
    m_curveUnified = qgetenv("QSG_GPU_CURVE_UNIFIED") != "0";
    const QByteArray tiledEnv = qgetenv("QSG_GPU_TILED");
    m_tiledEnabled = (tiledEnv == "1" || tiledEnv == "2")
            && m_rhi->resourceLimit(QRhi::MaxFragmentStorageBuffers) >= 6
            && storageBufferBindings > tileEntryBufferBinding;
    m_tiledEnabled &= !gles;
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
    } else {
        qCDebug(QSG_LOG_INFO, "  GPU culling: disabled (storage buffer binding %d unavailable)",
                cullChunkBufferBinding);
    }

    const char *arenaReason = !arenaRequested() ? "QSG_GPU_ARENA=0"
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

Renderer::~Renderer()
{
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
        m_dirtyStateRoots.clear();
        m_dirtyPrimNodes.clear();
        return;
    }

    if (state & (QSGNode::DirtyNodeAdded | QSGNode::DirtyNodeRemoved
                 | QSGNode::DirtySubtreeBlocked)) {
        queueStructuralUpdate(m_dirtyStateRoots, m_dirtyPrimNodes, m_needsStructuralUpdate);
        if (state & QSGNode::DirtyNodeRemoved) {
            nodeWasRemoved(node);
        }
        return;
    }

    if ((state & QSGNode::DirtyMatrix) && !m_needsFullRebuild
            && node->type() == QSGNode::TransformNodeType) {
        maybePromoteToRoot(node);
    }

    if (m_needsFullRebuild)
        return;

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
            const auto it = m_nodeToSlow.constFind(node);
            if (it != m_nodeToSlow.constEnd())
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
        const auto it = m_nodeToPrim.constFind(gn);
        if (it != m_nodeToPrim.constEnd()) {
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
        const auto it = m_nodeToRootSlot.constFind(node);
        if (it != m_nodeToRootSlot.constEnd()) {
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
    destroyGpuResources();
    m_needsFullRebuild = true;
}

void Renderer::destroyGpuResources()
{
    if (m_shared->cullTableOwner == this)
        m_shared->cullTableOwner = nullptr;
    m_opaquePipeline = nullptr;
    m_alphaPipeline = nullptr;
    for (TextureSet &set : m_textureSets)
        releaseTextureSet(set);
    m_textureSets.clear();
    m_srb = nullptr;
    if (usesGlesRecords(m_rhi))
        glesRecords.erase(this);
    if (canDeferQuadPipelines(m_rhi))
        deferredQuadPipelines.erase(this);
    m_textureSetSrbsDirty = true;
    deleteAndNull(m_primBuf, m_stateBuf, m_orderBuf, m_gradientBuf, m_clipBuf, m_rootBuf,
                  m_viewUbuf);
    m_viewDataCacheValid = false;
    qDeleteAll(m_arenaSpanIcbs);
    m_arenaSpanIcbs.clear();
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
    qDeleteAll(m_slowPipelines);
    m_slowPipelines.clear();
    qDeleteAll(m_stencilPipelines);
    m_stencilPipelines.clear();
    m_stencilChains.clear();
    deleteAndNull(m_stencilSrb, m_stencilVbuf, m_stencilIbuf, m_stencilUbuf);
    m_stencilSrbDirty = false;
    qDeleteAll(m_slowShaders);
    m_slowShaders.clear();
    qDeleteAll(m_slowSamplers);
    m_slowSamplers.clear();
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

static quint32 gradientRef(const PrimRecord &prim)
{
    quint32 g;
    memcpy(&g, &prim.extra[3], sizeof(g));
    return g;
}

static void setGradientRef(PrimRecord *prim, quint32 g)
{
    memcpy(&prim->extra[3], &g, sizeof(g));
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

static QRhiCommandBuffer::IndexFormat slowIndexFormat(const QSGGeometry &geometry)
{
    return geometry.indexType() == QSGGeometry::UnsignedIntType
            ? QRhiCommandBuffer::IndexUInt32 : QRhiCommandBuffer::IndexUInt16;
}

static void copySlowIndices(quint8 *dst, const QSGGeometry &geometry, quint32 bytes)
{
    const auto *src = static_cast<const quint8 *>(geometry.indexData());
    if (geometry.indexType() != QSGGeometry::UnsignedByteType) {
        memcpy(dst, src, bytes);
        return;
    }
    for (int i = 0; i < geometry.indexCount(); ++i) {
        const quint16 index = src[i];
        memcpy(dst + i * sizeof(index), &index, sizeof(index));
    }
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
                                 QRhiBuffer::UsageFlags usage, quint32 neededSize, bool &changed);


static bool slowVertexInputFormat(const QSGGeometry::Attribute &a,
                                  QRhiVertexInputAttribute::Format *format, quint32 *byteSize)
{
    if (a.type == QSGGeometry::FloatType) {
        static const QRhiVertexInputAttribute::Format f[] = {
            QRhiVertexInputAttribute::Float, QRhiVertexInputAttribute::Float2,
            QRhiVertexInputAttribute::Float3, QRhiVertexInputAttribute::Float4
        };
        if (a.tupleSize < 1 || a.tupleSize > 4)
            return false;
        *format = f[a.tupleSize - 1];
        *byteSize = quint32(a.tupleSize) * sizeof(float);
        return true;
    }
    if (a.type == QSGGeometry::UnsignedByteType) {
        if (a.tupleSize == 4)
            *format = QRhiVertexInputAttribute::UNormByte4;
        else if (a.tupleSize == 2)
            *format = QRhiVertexInputAttribute::UNormByte2;
        else if (a.tupleSize == 1)
            *format = QRhiVertexInputAttribute::UNormByte;
        else
            return false;
        *byteSize = quint32(a.tupleSize);
        return true;
    }
    return false;
}

static bool slowTopology(unsigned int mode, QRhiGraphicsPipeline::Topology *out)
{
    switch (mode) {
    case QSGGeometry::DrawTriangles: *out = QRhiGraphicsPipeline::Triangles; return true;
    case QSGGeometry::DrawTriangleStrip: *out = QRhiGraphicsPipeline::TriangleStrip; return true;
    case QSGGeometry::DrawLines: *out = QRhiGraphicsPipeline::Lines; return true;
    case QSGGeometry::DrawLineStrip: *out = QRhiGraphicsPipeline::LineStrip; return true;
    case QSGGeometry::DrawPoints: *out = QRhiGraphicsPipeline::Points; return true;
    default: return false;
    }
}

class RenderNodeState : public QSGRenderNode::RenderState
{
public:
    const QMatrix4x4 *projectionMatrix() const override { return m_projectionMatrix; }
    QRect scissorRect() const override { return m_scissorRect; }
    bool scissorEnabled() const override { return m_scissorEnabled; }
    int stencilValue() const override { return m_stencilValue; }
    bool stencilEnabled() const override { return m_stencilEnabled; }
    const QRegion *clipRegion() const override { return nullptr; }

    const QMatrix4x4 *m_projectionMatrix = nullptr;
    QRect m_scissorRect;
    bool m_scissorEnabled = false;
    int m_stencilValue = 0;
    bool m_stencilEnabled = false;
};

QSGMaterialShader *Renderer::slowShaderFor(QSGMaterial *material)
{
    if (!material)
        return nullptr;
    QSGMaterialType *type = material->type();
    auto it = m_slowShaders.constFind(type);
    if (it != m_slowShaders.constEnd())
        return it.value();

    QSGMaterialShader *shader = material->createShader(QSGRendererInterface::RenderMode2D);
    if (shader)
        m_context->initializeRhiShader(shader, QShader::StandardShader);
    m_slowShaders.insert(type, shader);
    return shader;
}

bool Renderer::addSlowElement(QSGGeometryNode *gn, QSGRenderNode *rn, const BuildContext &ctx)
{
    SlowElement e;
    e.node = gn;
    e.renderNode = rn;

    if (gn) {
        const QSGGeometry *g = gn->geometry();
        if (g->vertexCount() == 0)
            return true;
        QRhiGraphicsPipeline::Topology topology;
        if (!slowTopology(g->drawingMode(), &topology))
            return false;
        for (int i = 0; i < g->attributeCount(); ++i) {
            QRhiVertexInputAttribute::Format fmt;
            quint32 sz;
            if (!slowVertexInputFormat(g->attributes()[i], &fmt, &sz))
                return false;
        }
        e.shader = slowShaderFor(gn->activeMaterial());
        if (!e.shader)
            return false;

        const QSGMaterialShaderPrivate *sd = QSGMaterialShaderPrivate::get(e.shader);
        e.ubufSize = quint32(sd->masterUniformData.size());
        const quint32 align = m_rhi->ubufAlignment();
        e.ubufOffset = m_slowUbufBytes;
        m_slowUbufBytes += ((e.ubufSize + align - 1) / align) * align;

        e.vbOffset = quint32(m_slowVertexData.size());
        e.vertexCount = quint32(g->vertexCount());
        e.vbCapacity = e.vertexCount * quint32(g->sizeOfVertex());
        const auto *vsrc = static_cast<const quint8 *>(g->vertexData());
        m_slowVertexData.insert(m_slowVertexData.end(), vsrc, vsrc + e.vbCapacity);

        e.indexCount = quint32(g->indexCount());
        if (e.indexCount > 0) {
            e.indexFormat = slowIndexFormat(*g);
            while (m_slowIndexData.size() % 4 != 0)
                m_slowIndexData.push_back(0);
            e.ibOffset = quint32(m_slowIndexData.size());
            e.ibCapacity = e.indexCount * arenaIndexBytes(e.indexFormat);
            m_slowIndexData.resize(m_slowIndexData.size() + e.ibCapacity);
            copySlowIndices(m_slowIndexData.data() + e.ibOffset, *g, e.ibCapacity);
        }
    }

    const NodeStateRecord state = makeStateRecord(ctx.local, ctx.opacity, ctx.clipIndex, ctx.rootSlot);
    e.stateIndex = quint32(m_states.size());
    m_states.push_back(state);

    e.primIndex = quint32(m_prims.size());
    const quint32 slowIndex = quint32(m_slowElems.size());

    PrimRecord prim = {};
    prim.stateIndex = e.stateIndex;
    prim.kindTex = quint32(MaterialKind::Slow);
    m_prims.push_back(prim);
    m_primTex.push_back(TexRef());
    m_primIsOpaque.push_back(0);
    m_primIsCore.push_back(0);
    m_arenaRefs.push_back(ArenaRef());
    m_primSlow.push_back(slowIndex);

    m_slowElems.push_back(e);
    m_paintOrder.push_back(e.primIndex);
    if (gn) {
        PrimSpan span;
        span.firstPrim = e.primIndex;
        span.primCount = 1;
        span.stateIndex = e.stateIndex;
        m_nodeToPrim.insert(gn, span);
    } else {
        m_nodeToSlow.insert(rn, slowIndex);
    }
    return true;
}

void Renderer::markAllSlowElementsDirty()
{
    for (SlowElement &e : m_slowElems)
        e.needsPrepare = true;
}

QRhiScissor Renderer::scissorForClip(quint32 clipIndex) const
{
    const QRect vr = viewportRect();
    const QRect viewport(vr.x(), deviceRect().bottom() - vr.bottom(), vr.width(), vr.height());
    if (clipIndex == ClipNone || clipIndex >= quint32(m_resolvedClipDeviceRects.size()))
        return QRhiScissor(viewport.x(), viewport.y(), viewport.width(), viewport.height());

    const QRect device(QPoint(), deviceRect().size());
    const bool remap = viewport != device && usesGlesOrderBuffer(m_orderBuf);
    QRect r = remap ? device : viewport;
    for (quint32 i = clipIndex; i != ClipNone; i = m_resolvedClips[i].parentIndex) {
        if (m_clips[i].rectangular && m_resolvedClips[i].kind == 0)
            r &= m_resolvedClipDeviceRects[i];
    }
    if (remap && !r.isEmpty()) {
        const double sx = double(viewport.width()) / device.width();
        const double sy = double(viewport.height()) / device.height();
        const int x = qRound(r.x() * sx);
        const int y = qRound(r.y() * sy);
        return QRhiScissor(viewport.x() + x, viewport.y() + y,
                           qRound((r.x() + r.width()) * sx) - x,
                           qRound((r.y() + r.height()) * sy) - y);
    }
    return QRhiScissor(r.x(), r.y(), r.width(), r.height());
}

void Renderer::prepareRenderNode(SlowElement &e)
{
    QSGRenderNodePrivate *rd = QSGRenderNodePrivate::get(e.renderNode);
    const NodeStateRecord &state = m_states[e.stateIndex];

    rd->m_localMatrix = m_roots[state.rootIndex].abs * xformMatrix(state.xform);
    rd->m_matrix = &rd->m_localMatrix;
    rd->m_opacity = state.opacity;

    rd->m_clip_list = nullptr;
    QSGNode *clip = e.renderNode->parent();
    while (clip && clip != rootNode()) {
        if (clip->type() == QSGNode::ClipNodeType) {
            rd->m_clip_list = static_cast<QSGClipNode *>(clip);
            break;
        }
        clip = clip->parent();
    }

    rd->m_rt = renderTarget();
    rd->m_projectionMatrix.resize(1);
    rd->m_projectionMatrix[0] = projectionMatrix(0);
    rd->m_projectionMatrix[0](2, 2) = m_zRangeValue;
    rd->m_projectionMatrix[0](2, 3) = m_prims[e.primIndex].z;

    e.renderNode->prepare();
    e.needsPrepare = false;
}

static bool needsBlendConstant(QRhiGraphicsPipeline::BlendFactor factor)
{
    return factor == QRhiGraphicsPipeline::ConstantColor
            || factor == QRhiGraphicsPipeline::OneMinusConstantColor
            || factor == QRhiGraphicsPipeline::ConstantAlpha
            || factor == QRhiGraphicsPipeline::OneMinusConstantAlpha;
}

static const char *samplerTypeName(QShaderDescription::VariableType type)
{
    switch (type) {
    case QShaderDescription::Sampler1D:
        return "sampler1D";
    case QShaderDescription::Sampler2D:
        return "sampler2D";
    case QShaderDescription::Sampler2DMS:
        return "sampler2DMS";
    case QShaderDescription::Sampler3D:
        return "sampler3D";
    case QShaderDescription::SamplerCube:
        return "samplerCube";
    case QShaderDescription::Sampler1DArray:
        return "sampler1DArray";
    case QShaderDescription::Sampler2DArray:
        return "sampler2DArray";
    case QShaderDescription::Sampler2DMSArray:
        return "sampler2DMSArray";
    case QShaderDescription::Sampler3DArray:
        return "sampler3DArray";
    case QShaderDescription::SamplerCubeArray:
        return "samplerCubeArray";
    case QShaderDescription::SamplerRect:
        return "sampler2DRect";
    case QShaderDescription::SamplerBuffer:
        return "samplerBuffer";
    case QShaderDescription::SamplerExternalOES:
        return "samplerExternalOES";
    default:
        return "sampler";
    }
}

static QRhiSampler *fallbackSampler(SharedState *shared)
{
    if (!shared->samplers.isEmpty())
        return shared->samplers.constBegin().value();
    auto sampler = std::unique_ptr<QRhiSampler>(shared->rhi->newSampler(
            QRhiSampler::Nearest, QRhiSampler::Nearest, QRhiSampler::None,
            QRhiSampler::ClampToEdge, QRhiSampler::ClampToEdge));
    if (!sampler->create())
        return nullptr;
    shared->samplers.insert(0, sampler.get());
    return sampler.release();
}

void Renderer::prepareSlowElement(SlowElement &e, QRhiResourceUpdateBatch *rub)
{
    if (e.renderNode) {
        prepareRenderNode(e);
        return;
    }

    QSGMaterial *material = e.node->activeMaterial();
    QSGMaterialShader *shader = e.shader;
    QSGMaterialShaderPrivate *sd = QSGMaterialShaderPrivate::get(shader);
    const NodeStateRecord &nsr = m_states[e.stateIndex];

    m_current_model_view_matrix = m_roots[nsr.rootIndex].abs * xformMatrix(nsr.xform);
    m_current_determinant = m_current_model_view_matrix.determinant();
    m_current_opacity = nsr.opacity;
    m_current_projection_matrix[0] = projectionMatrix(0);
    m_current_projection_matrix[0](2, 2) = m_zRangeValue;
    m_current_projection_matrix[0](2, 3) = m_prims[e.primIndex].z;
    m_current_resource_update_batch = rub;

    QSGMaterialShader::RenderState renderState = state(
            QSGMaterialShader::RenderState::DirtyMatrix
            | QSGMaterialShader::RenderState::DirtyOpacity);

    QVarLengthArray<QRhiShaderResourceBinding, 8> bindings;

    if (sd->ubufBinding >= 0) {
        m_current_uniform_data = &sd->masterUniformData;
        shader->updateUniformData(renderState, material, nullptr);
        m_current_uniform_data = nullptr;
        rub->updateDynamicBuffer(m_slowUbuf, e.ubufOffset, sd->masterUniformData.size(),
                                 sd->masterUniformData.constData());
        bindings.append(QRhiShaderResourceBinding::uniformBuffer(
                sd->ubufBinding, sd->ubufStages, m_slowUbuf, e.ubufOffset,
                quint32(sd->masterUniformData.size())));
    }

    for (int binding = 0; binding < QSGMaterialShaderPrivate::MAX_SHADER_RESOURCE_BINDINGS;
         ++binding) {
        const QRhiShaderResourceBinding::StageFlags stages =
                sd->combinedImageSamplerBindings[binding];
        if (!stages)
            continue;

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

        QVarLengthArray<QRhiShaderResourceBinding::TextureAndSampler, 4> texSamplers;
        for (QSGTexture *t : textures) {
            QRhiTexture *rhiTex = nullptr;
            QRhiSampler *sampler = nullptr;
            if (t) {
                rhiTex = t->rhiTexture();
                const QSGSamplerDescription desc = QSGSamplerDescription::fromTexture(t);
                sampler = m_slowSamplers.value(desc);
                if (!sampler) {
                    const auto rhiFilter = [](QSGTexture::Filtering f) {
                        return f == QSGTexture::Nearest ? QRhiSampler::Nearest
                                                        : QRhiSampler::Linear;
                    };
                    const auto rhiWrap = [](QSGTexture::WrapMode m) {
                        switch (m) {
                        case QSGTexture::Repeat: return QRhiSampler::Repeat;
                        case QSGTexture::MirroredRepeat: return QRhiSampler::Mirror;
                        default: return QRhiSampler::ClampToEdge;
                        }
                    };
                    sampler = m_rhi->newSampler(
                            rhiFilter(desc.filtering), rhiFilter(desc.filtering),
                            desc.mipmapFiltering == QSGTexture::None
                                    ? QRhiSampler::None
                                    : (desc.mipmapFiltering == QSGTexture::Nearest
                                               ? QRhiSampler::Nearest : QRhiSampler::Linear),
                            rhiWrap(desc.horizontalWrap), rhiWrap(desc.verticalWrap));
                    if (sampler->create())
                        m_slowSamplers.insert(desc, sampler);
                    else
                        deleteAndNull(sampler);
                }
            }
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
            if (!t)
                sampler = fallbackSampler(m_shared);
            if (!sampler) {
                m_current_resource_update_batch = nullptr;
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

    m_current_resource_update_batch = nullptr;

    if (!e.srb) {
        e.srb = m_rhi->newShaderResourceBindings();
        e.srb->setBindings(bindings.cbegin(), bindings.cend());
        if (!e.srb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create slow-path srb");
            delete e.srb;
            e.srb = nullptr;
            return;
        }
    } else if (!std::equal(bindings.cbegin(), bindings.cend(),
                           e.srb->cbeginBindings(), e.srb->cendBindings())) {
        const bool sameLayout = std::equal(bindings.cbegin(), bindings.cend(),
                                           e.srb->cbeginBindings(), e.srb->cendBindings(),
                                           [](const QRhiShaderResourceBinding &a,
                                              const QRhiShaderResourceBinding &b) {
            return a.isLayoutCompatible(b);
        });
        e.srb->setBindings(bindings.cbegin(), bindings.cend());
        if (sameLayout) {
            e.srb->updateResources();
        } else if (!e.srb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create slow-path srb");
            delete e.srb;
            e.srb = nullptr;
            return;
        }
    }

    QSGMaterialShader::GraphicsPipelineState ps;
    ps.blendEnable = (material->flags() & QSGMaterial::Blending) || nsr.opacity <= 0.999f;
    ps.srcColor = QSGMaterialShader::GraphicsPipelineState::One;
    ps.dstColor = QSGMaterialShader::GraphicsPipelineState::OneMinusSrcAlpha;
    ps.srcAlpha = QSGMaterialShader::GraphicsPipelineState::One;
    ps.dstAlpha = QSGMaterialShader::GraphicsPipelineState::OneMinusSrcAlpha;
    ps.opColor = QSGMaterialShader::GraphicsPipelineState::BlendOp::Add;
    ps.opAlpha = QSGMaterialShader::GraphicsPipelineState::BlendOp::Add;
    ps.colorWrite = QSGMaterialShader::GraphicsPipelineState::ColorMask(
            QSGMaterialShader::GraphicsPipelineState::R
            | QSGMaterialShader::GraphicsPipelineState::G
            | QSGMaterialShader::GraphicsPipelineState::B
            | QSGMaterialShader::GraphicsPipelineState::A);
    ps.cullMode = QSGMaterialShader::GraphicsPipelineState::CullNone;
    ps.polygonMode = QSGMaterialShader::GraphicsPipelineState::Fill;
    ps.separateBlendFactors = false;
    if (shader->flags().testFlag(QSGMaterialShader::UpdatesGraphicsPipelineState))
        shader->updateGraphicsPipelineState(renderState, &ps, material, nullptr);
    e.blendConstant = ps.blendConstant;

    const QSGGeometry *g = e.node->geometry();
    QRhiGraphicsPipeline::Topology topology = QRhiGraphicsPipeline::Triangles;
    slowTopology(g->drawingMode(), &topology);
    const bool wireframe = ps.polygonMode == QSGMaterialShader::GraphicsPipelineState::Line
            && m_rhi->isFeatureSupported(QRhi::NonFillPolygonMode);
    const bool drawsLines = wireframe || topology == QRhiGraphicsPipeline::Lines
            || topology == QRhiGraphicsPipeline::LineStrip;
    const float lineWidth = drawsLines && m_rhi->isFeatureSupported(QRhi::WideLines)
            && g->lineWidth() > 0.0f ? g->lineWidth() : 1.0f;

    const quint64 stateKey = quint64(ps.blendEnable) | (quint64(ps.srcColor) << 1)
            | (quint64(ps.dstColor) << 7) | (quint64(ps.srcAlpha) << 13)
            | (quint64(ps.dstAlpha) << 19) | (quint64(ps.opColor) << 25)
            | (quint64(quint32(ps.colorWrite.toInt())) << 30) | (quint64(ps.cullMode) << 35)
            | (quint64(ps.separateBlendFactors) << 38) | (quint64(ps.opAlpha) << 40)
            | (quint64(invertFrontFace()) << 44) | (quint64(e.stencil) << 45)
            | (quint64(wireframe) << 46);
    QRhiVertexInputLayout layout;
    layout.setBindings({ { quint32(g->sizeOfVertex()) } });
    QVarLengthArray<QRhiVertexInputAttribute, 8> attrs;
    quint32 offset = 0;
    for (int i = 0; i < g->attributeCount(); ++i) {
        const QSGGeometry::Attribute &a = g->attributes()[i];
        QRhiVertexInputAttribute::Format fmt;
        quint32 sz;
        if (!slowVertexInputFormat(a, &fmt, &sz)) {
            e.pipeline = nullptr;
            return;
        }
        attrs.append({ 0, a.position, fmt, offset });
        offset += sz;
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
    pipeline->setDepthWrite(false);
    pipeline->setDepthOp(QRhiGraphicsPipeline::Less);
    QRhiGraphicsPipeline::Flags flags = QRhiGraphicsPipeline::UsesScissor;
    if (e.stencil) {
        flags |= QRhiGraphicsPipeline::UsesStencilRef;
        pipeline->setStencilTest(true);
        constexpr QRhiGraphicsPipeline::StencilOpState stencilOp {
            .compareOp = QRhiGraphicsPipeline::Equal
        };
        pipeline->setStencilFront(stencilOp);
        pipeline->setStencilBack(stencilOp);
    }
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.enable = ps.blendEnable;
    blend.srcColor = QRhiGraphicsPipeline::BlendFactor(ps.srcColor);
    blend.dstColor = QRhiGraphicsPipeline::BlendFactor(ps.dstColor);
    blend.srcAlpha = QRhiGraphicsPipeline::BlendFactor(
            ps.separateBlendFactors ? ps.srcAlpha : ps.srcColor);
    blend.dstAlpha = QRhiGraphicsPipeline::BlendFactor(
            ps.separateBlendFactors ? ps.dstAlpha : ps.dstColor);
    blend.opColor = QRhiGraphicsPipeline::BlendOp(ps.opColor);
    blend.opAlpha = QRhiGraphicsPipeline::BlendOp(ps.opAlpha);
    blend.colorWrite = QRhiGraphicsPipeline::ColorMask(int(ps.colorWrite));
    if (needsBlendConstant(blend.srcColor) || needsBlendConstant(blend.dstColor)
            || needsBlendConstant(blend.srcAlpha) || needsBlendConstant(blend.dstAlpha))
    {
        flags |= QRhiGraphicsPipeline::UsesBlendConstants;
    }
    pipeline->setFlags(flags);
    pipeline->setTargetBlends({ blend });
    pipeline->setCullMode(QRhiGraphicsPipeline::CullMode(ps.cullMode));
    pipeline->setFrontFace(invertFrontFace() ? QRhiGraphicsPipeline::CW
                                             : QRhiGraphicsPipeline::CCW);
    if (!pipeline->create()) {
        qCWarning(lcGpuRenderer, "Failed to create slow-path pipeline");
        e.pipeline = nullptr;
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
    for (SlowElement &e : m_slowElems) {
        if (e.needsPrepare || e.renderNode)
            prepareSlowElement(e, rub);
    }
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
    const quint32 ubufAlign = m_rhi->ubufAlignment();

    for (SlowElement &e : m_slowElems) {
        const quint32 clipIndex = m_states[e.stateIndex].clipIndex;
        const bool stencil = clipIndex != ClipNone && m_clipChainHasNonAabb[clipIndex];
        if (std::exchange(e.stencil, stencil) != stencil)
            e.needsPrepare = true;
        if (!stencil)
            continue;
        auto it = m_stencilChains.find(clipIndex);
        if (it != m_stencilChains.end()) {
            e.stencilRef = it->testRef;
            continue;
        }

        StencilChain chain;
        QVarLengthArray<quint32, 8> recs;
        for (quint32 i = clipIndex; i != ClipNone; i = m_clips[i].parentIndex) {
            if (!m_clips[i].rectangular || m_resolvedClips[i].kind != 0)
                recs.append(i);
        }
        std::reverse(recs.begin(), recs.end());

        if (recs.isEmpty() || recs.size() > 255 - refCounter) {
            qCWarning(lcGpuRenderer, "Invalid or exhausted stencil clip references");
            continue;
        }
        const int base = refCounter + 1;
        for (int j = 0; j < recs.size(); ++j) {
            const ClipRecord &rec = m_clips[recs[j]];
            const QSGGeometry *g = rec.node->geometry();
            if (!g || !g->attributeCount() || !g->vertexCount())
                break;

            StencilDrawCall dc;
            dc.ps = stencilPipelineFor(g, j == 0);
            if (!dc.ps)
                break;
            dc.stencilRef = j == 0 ? base : base + j - 1;

            const quint32 vbytes = quint32(g->vertexCount()) * quint32(g->sizeOfVertex());
            while (vdata.size() % 4 != 0)
                vdata.push_back(0);
            dc.vbufOffset = quint32(vdata.size());
            const auto *vsrc = static_cast<const quint8 *>(g->vertexData());
            vdata.insert(vdata.end(), vsrc, vsrc + vbytes);
            dc.vertexCount = quint32(g->vertexCount());

            dc.indexCount = quint32(g->indexCount());
            if (dc.indexCount > 0) {
                dc.indexFormat = slowIndexFormat(*g);
                while (idata.size() % 4 != 0)
                    idata.push_back(0);
                dc.ibufOffset = quint32(idata.size());
                const quint32 ibytes = dc.indexCount * arenaIndexBytes(dc.indexFormat);
                idata.resize(idata.size() + ibytes);
                copySlowIndices(idata.data() + dc.ibufOffset, *g, ibytes);
            }

            while (udata.size() % ubufAlign != 0)
                udata.push_back(0);
            dc.ubufOffset = quint32(udata.size());
            const QMatrix4x4 m = projectionMatrix(0)
                    * (m_roots[rec.rootIndex].abs * rec.local);
            const quint8 *msrc = reinterpret_cast<const quint8 *>(m.constData());
            udata.insert(udata.end(), msrc, msrc + 64);

            chain.draws.append(dc);
        }
        if (chain.draws.size() != recs.size())
            continue;
        chain.testRef = base + chain.draws.size() - 1;
        refCounter = chain.testRef;
        e.stencilRef = chain.testRef;
        m_stencilChains.insert(clipIndex, chain);
    }

    if (udata.empty())
        return;

    const auto ensureDynBuffer = [this](QRhiBuffer **buf, QRhiBuffer::UsageFlags usage,
                                        quint32 needed) {
        if (needed == 0)
            return true;
        if (!*buf || (*buf)->size() < needed) {
            delete *buf;
            *buf = m_rhi->newBuffer(QRhiBuffer::Dynamic, usage, qMax(needed, 256u));
            if (!(*buf)->create()) {
                delete *buf;
                *buf = nullptr;
                return false;
            }
            if (usage.testFlag(QRhiBuffer::UniformBuffer))
                m_stencilSrbDirty = true;
        }
        return true;
    };
    if (!ensureDynBuffer(&m_stencilVbuf, QRhiBuffer::VertexBuffer, quint32(vdata.size()))
            || !ensureDynBuffer(&m_stencilIbuf, QRhiBuffer::IndexBuffer, quint32(idata.size()))
            || !ensureDynBuffer(&m_stencilUbuf, QRhiBuffer::UniformBuffer, quint32(udata.size()))) {
        qCWarning(lcGpuRenderer, "Failed to create stencil clip buffers");
        m_stencilChains.clear();
        return;
    }

    if (!vdata.empty())
        rub->updateDynamicBuffer(m_stencilVbuf, 0, quint32(vdata.size()), vdata.data());
    if (!idata.empty())
        rub->updateDynamicBuffer(m_stencilIbuf, 0, quint32(idata.size()), idata.data());
    if (!udata.empty())
        rub->updateDynamicBuffer(m_stencilUbuf, 0, quint32(udata.size()), udata.data());

    if (!m_stencilSrb || m_stencilSrbDirty) {
        if (!m_stencilSrb)
            m_stencilSrb = m_rhi->newShaderResourceBindings();
        m_stencilSrb->setBindings({ QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(
                0, QRhiShaderResourceBinding::VertexStage, m_stencilUbuf, 64) });
        if (!m_stencilSrb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create stencil clip srb");
            delete m_stencilSrb;
            m_stencilSrb = nullptr;
            m_stencilChains.clear();
            return;
        }
        m_stencilSrbDirty = false;
    }
}

QRhiGraphicsPipeline *Renderer::stencilPipelineFor(const QSGGeometry *g, bool first)
{
    QRhiGraphicsPipeline::Topology topology = QRhiGraphicsPipeline::TriangleStrip;
    switch (g->drawingMode()) {
    case QSGGeometry::DrawTriangles: topology = QRhiGraphicsPipeline::Triangles; break;
    case QSGGeometry::DrawTriangleStrip: topology = QRhiGraphicsPipeline::TriangleStrip; break;
    case QSGGeometry::DrawTriangleFan: topology = QRhiGraphicsPipeline::TriangleFan; break;
    default: return nullptr;
    }
    QRhiVertexInputAttribute::Format fmt;
    quint32 sz;
    if (!slowVertexInputFormat(g->attributes()[0], &fmt, &sz))
        return nullptr;

    const StencilPipelineKey key{ quint32(topology), quint32(fmt),
                                  quint32(g->sizeOfVertex()), first };
    QRhiGraphicsPipeline *&ps = m_stencilPipelines[key];
    if (ps)
        return ps;

    if (!m_shared->stencilVs.isValid()) {
        m_shared->stencilVs = QSGMaterialShaderPrivate::loadShader(
                QLatin1String(":/qt-project.org/scenegraph/shaders_ng/stencilclip.vert.qsb"));
        m_shared->stencilFs = QSGMaterialShaderPrivate::loadShader(
                QLatin1String(":/qt-project.org/scenegraph/shaders_ng/stencilclip.frag.qsb"));
    }
    if (!m_shared->stencilVs.isValid() || !m_shared->stencilFs.isValid())
        return nullptr;
    if (!m_stencilSrb) {
        if (!m_stencilUbuf) {
            std::unique_ptr<QRhiBuffer> ubuf(
                    m_rhi->newBuffer(QRhiBuffer::Dynamic, QRhiBuffer::UniformBuffer, 256));
            if (!ubuf->create())
                return nullptr;
            m_stencilUbuf = ubuf.release();
        }
        std::unique_ptr<QRhiShaderResourceBindings> srb(m_rhi->newShaderResourceBindings());
        srb->setBindings({ QRhiShaderResourceBinding::uniformBufferWithDynamicOffset(
                0, QRhiShaderResourceBinding::VertexStage, m_stencilUbuf, 64) });
        if (!srb->create())
            return nullptr;
        m_stencilSrb = srb.release();
        m_stencilSrbDirty = false;
    }

    ps = m_rhi->newGraphicsPipeline();
    ps->setFlags(QRhiGraphicsPipeline::UsesStencilRef);
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.colorWrite = {};
    ps->setTargetBlends({ blend });
    ps->setStencilTest(true);
    constexpr QRhiGraphicsPipeline::StencilOpState firstStencilOp {
        .passOp = QRhiGraphicsPipeline::Replace
    };
    constexpr QRhiGraphicsPipeline::StencilOpState nextStencilOp {
        .passOp = QRhiGraphicsPipeline::IncrementAndClamp,
        .compareOp = QRhiGraphicsPipeline::Equal
    };
    const QRhiGraphicsPipeline::StencilOpState &stencilOp = first ? firstStencilOp : nextStencilOp;
    ps->setStencilFront(stencilOp);
    ps->setStencilBack(stencilOp);
    ps->setTopology(topology);
    setPipelineShaders(ps, m_shared->stencilVs, m_shared->stencilFs);
    QRhiVertexInputLayout inputLayout;
    inputLayout.setBindings({ QRhiVertexInputBinding(quint32(g->sizeOfVertex())) });
    inputLayout.setAttributes({ QRhiVertexInputAttribute(0, 0, fmt, 0) });
    ps->setVertexInputLayout(inputLayout);
    setPipelineTarget(ps, m_stencilSrb, renderTarget());
    if (!ps->create()) {
        qCWarning(lcGpuRenderer, "Failed to create stencil clip pipeline");
        delete ps;
        ps = nullptr;
    }
    return ps;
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
        const QRhiCommandBuffer::VertexInput vin(m_stencilVbuf, dc.vbufOffset);
        if (dc.indexCount > 0) {
            cb->setVertexInput(0, 1, &vin, m_stencilIbuf, dc.ibufOffset, dc.indexFormat);
            cb->drawIndexed(dc.indexCount);
        } else {
            cb->setVertexInput(0, 1, &vin);
            cb->draw(dc.vertexCount);
        }
    }
}

void Renderer::drawSlowElement(const SlowElement &e, const QRhiViewport &viewport)
{
    if (!e.pipeline || !e.srb)
        return;
    QRhiCommandBuffer *cb = renderTarget().cb;
    cb->setGraphicsPipeline(e.pipeline);
    if (e.pipeline->flags().testFlag(QRhiGraphicsPipeline::UsesBlendConstants))
        cb->setBlendConstants(e.blendConstant);
    cb->setViewport(viewport);
    cb->setScissor(scissorForClip(m_states[e.stateIndex].clipIndex));
    if (e.stencil)
        cb->setStencilRef(e.stencilRef);
    cb->setShaderResources(e.srb);
    const QRhiCommandBuffer::VertexInput vin(m_slowVbuf, e.vbOffset);
    if (e.indexCount > 0) {
        cb->setVertexInput(0, 1, &vin, m_slowIbuf, e.ibOffset, e.indexFormat);
        cb->drawIndexed(e.indexCount);
    } else {
        cb->setVertexInput(0, 1, &vin);
        cb->draw(e.vertexCount);
    }
}

void Renderer::drawRenderNode(const SlowElement &e, const QRhiViewport &viewport)
{
    QSGRenderNodePrivate *rd = QSGRenderNodePrivate::get(e.renderNode);

    RenderNodeState state;
    state.m_projectionMatrix = &rd->m_projectionMatrix[0];
    const quint32 clipIndex = m_states[e.stateIndex].clipIndex;
    state.m_scissorEnabled = clipIndex != ClipNone;
    const QRhiScissor sc = scissorForClip(clipIndex);
    const std::array<int, 4> scv = sc.scissor();
    state.m_scissorRect = QRect(scv[0], scv[1], scv[2], scv[3]);

    QRhiCommandBuffer *cb = renderTarget().cb;
    state.m_stencilEnabled = e.stencil;
    state.m_stencilValue = e.stencil ? e.stencilRef : 0;
    cb->setViewport(viewport);
    const bool needsExternal = !e.renderNode->flags().testFlag(QSGRenderNode::NoExternalRendering);
    if (needsExternal)
        cb->beginExternal();
    e.renderNode->render(&state);
    if (needsExternal)
        cb->endExternal();
}

quint32 Renderer::pushClip(QSGClipNode *clip, const BuildContext &ctx)
{
    if (ctx.clipIndex == ClipUnsupported)
        return ClipUnsupported;

    if (!clip->isRectangular()) {
        const QSGGeometry *g = clip->geometry();
        const bool stampable = g && g->vertexCount() > 0
                && g->attributeCount() > 0
                && (g->drawingMode() == QSGGeometry::DrawTriangles
                    || g->drawingMode() == QSGGeometry::DrawTriangleStrip
                    || (g->drawingMode() == QSGGeometry::DrawTriangleFan
                        && m_rhi->isFeatureSupported(QRhi::TriangleFanTopology)));
        if (!stampable)
            return ClipUnsupported;
    }

    ClipRecord rec;
    rec.bbox = clip->clipRect();
    rec.local = ctx.local;
    rec.rootIndex = ctx.rootSlot;
    rec.parentIndex = ctx.clipIndex;
    rec.node = clip;
    rec.rectangular = clip->isRectangular();

    for (quint32 slot = ctx.rootSlot; slot != 0; slot = m_roots[slot].parentSlot)
        m_roots[slot].hasClipsBelow = true;

    const quint32 index = quint32(m_clips.size());
    m_clips.push_back(rec);
    m_clipNodeToIndex.insert(clip, index);

    const bool parentNonRect = rec.parentIndex != ClipNone
            && m_clipChainHasNonRect[rec.parentIndex];
    m_clipChainHasNonAabb.push_back(0);
    m_clipChainHasNonRect.push_back(parentNonRect || !rec.rectangular);
    return index;
}

bool Renderer::resolveClip(size_t i, const QRect &deviceRect, const QMatrix4x4 &proj,
                           const QMatrix4x4 &invProj)
{
    const ClipRecord &c = m_clips[i];
    const quint32 oldKind = m_resolvedClips[i].kind;

    m_clipChainHasNonAabb[i] = !c.rectangular
            || (c.parentIndex != ClipNone && m_clipChainHasNonAabb[c.parentIndex]);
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
        const QMatrix4x4 inv = sceneMatrix.inverted();
        ResolvedClip &out = m_resolvedClips[i];
        out.rect[0] = float(c.bbox.left());
        out.rect[1] = float(c.bbox.top());
        out.rect[2] = float(c.bbox.right());
        out.rect[3] = float(c.bbox.bottom());
        for (int k = 0; k < 4; ++k) {
            out.inv0[k] = inv(0, k);
            out.inv1[k] = inv(1, k);
            out.inv3[k] = inv(3, k);
        }
        out.parentIndex = c.parentIndex;
        out.kind = 1;
        if (oldKind != 1)
            m_runClipsStale = true;
        m_clipChainHasNonAabb[i] = 1;
        m_resolvedClipDeviceRects[i] = QRect();
        return true;
    }

    const QRectF bbox = c.bbox;
    const qreal invW = 1 / m(3, 3);
    qreal fx1, fy1, fx2, fy2;
    if (noRotate) {
        fx1 = (bbox.left() * m(0, 0) + m(0, 3)) * invW;
        fy1 = (bbox.bottom() * m(1, 1) + m(1, 3)) * invW;
        fx2 = (bbox.right() * m(0, 0) + m(0, 3)) * invW;
        fy2 = (bbox.top() * m(1, 1) + m(1, 3)) * invW;
    } else {
        fx1 = (bbox.bottom() * m(0, 1) + m(0, 3)) * invW;
        fy1 = (bbox.left() * m(1, 0) + m(1, 3)) * invW;
        fx2 = (bbox.top() * m(0, 1) + m(0, 3)) * invW;
        fy2 = (bbox.right() * m(1, 0) + m(1, 3)) * invW;
    }
    if (fx1 > fx2)
        qSwap(fx1, fx2);
    if (fy1 > fy2)
        qSwap(fy1, fy2);

    const qint32 ix1 = qRound((fx1 + 1) * deviceRect.width() * qreal(0.5));
    const qint32 iy1 = qRound((fy1 + 1) * deviceRect.height() * qreal(0.5));
    const qint32 ix2 = qRound((fx2 + 1) * deviceRect.width() * qreal(0.5));
    const qint32 iy2 = qRound((fy2 + 1) * deviceRect.height() * qreal(0.5));

    const QRect devRect(ix1, iy1, ix2 - ix1, iy2 - iy1);
    if (usesGlesRecords(m_rhi) && m_resolvedClipDeviceRects[i].isEmpty() != devRect.isEmpty())
        m_runClipsStale = true;
    m_resolvedClipDeviceRects[i] = devRect;

    const QPointF s0 = invProj.map(
            QPointF(devRect.x() / (deviceRect.width() * 0.5) - 1.0,
                    devRect.y() / (deviceRect.height() * 0.5) - 1.0));
    const QPointF s1 = invProj.map(
            QPointF((devRect.x() + devRect.width()) / (deviceRect.width() * 0.5) - 1.0,
                    (devRect.y() + devRect.height()) / (deviceRect.height() * 0.5) - 1.0));
    m_resolvedClips[i] = ResolvedClip{{float(qMin(s0.x(), s1.x())), float(qMin(s0.y(), s1.y())),
                                       float(qMax(s0.x(), s1.x())), float(qMax(s0.y(), s1.y()))},
                                      {}, {}, {}, c.parentIndex, 0, 0, 0};
    if (oldKind != 0)
        m_runClipsStale = true;
    return true;
}

bool Renderer::resolveClips()
{
    m_resolvedClips.resize(m_clips.size());
    m_resolvedClipDeviceRects.resize(m_clips.size());
    const QRect deviceRect = this->deviceRect();
    const QMatrix4x4 proj = projectionMatrixWithNativeNDC(0);
    const QMatrix4x4 invProj = proj.inverted();
    for (size_t i = 0; i < m_clips.size(); ++i) {
        if (!resolveClip(i, deviceRect, proj, invProj))
            return false;
    }
    m_clipsNeedResolveUpload = true;
    return true;
}

bool Renderer::resolvePatchedClips(bool rootsChanged)
{
    if (m_resolvedClips.size() != m_clips.size())
        return resolveClips();
    const QRect deviceRect = this->deviceRect();
    const QMatrix4x4 proj = projectionMatrixWithNativeNDC(0);
    const QMatrix4x4 invProj = proj.inverted();
    for (size_t i = 0; i < m_clips.size(); ++i) {
        const bool moved = (m_anyClipPatched && m_clipPatched[i])
                || (rootsChanged && m_rootChanged[m_clips[i].rootIndex]);
        if (!moved) {
            const auto &c = m_clips[i];
            m_clipChainHasNonAabb[i] = !c.rectangular || m_resolvedClips[i].kind != 0
                    || (c.parentIndex != ClipNone && m_clipChainHasNonAabb[c.parentIndex]);
            continue;
        }
        if (!resolveClip(i, deviceRect, proj, invProj))
            return false;
        m_dirtyClips.add(quint32(i));
    }
    return true;
}

quint32 Renderer::allocatePrimSlots(quint32 count)
{
    int best = -1;
    for (int i = 0; i < int(m_freeSpans.size()); ++i) {
        const quint32 cap = m_freeSpans[i].capacity;
        if (cap == count) {
            best = i;
            break;
        }
        if (cap > count && (best < 0 || cap < m_freeSpans[best].capacity))
            best = i;
    }
    quint32 first;
    if (best >= 0) {
        FreeSpan &fs = m_freeSpans[best];
        first = fs.firstPrim;
        if (fs.capacity == count) {
            m_freeSpans.erase(m_freeSpans.begin() + best);
        } else {
            fs.firstPrim += count;
            fs.capacity -= count;
        }
    } else {
        first = quint32(m_prims.size());
        m_prims.resize(first + count);
        m_primTex.resize(first + count);
        m_primSet.resize(first + count, AnySet);
        m_primIsOpaque.resize(first + count, 0);
        m_primIsCore.resize(first + count, 0);
        m_arenaRefs.resize(first + count);
        m_primSlow.resize(first + count, SlowNone);
    }
    m_livePrimSlots += count;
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

void Renderer::freeSpan(const PrimSpan &span)
{
    for (quint32 p = span.firstPrim; p < span.firstPrim + span.capacity; ++p) {
        const quint32 set = m_primSet[p];
        if (m_primTex[p].texture && set != AnySet && set < quint32(m_textureSets.size())) {
            TextureSet &ts = m_textureSets[set];
            const int slot = ts.page ? int((m_prims[p].kindTex >> 13) & 0x3ffu)
                                     : int((m_prims[p].kindTex >> 8) & 0xfu);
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
    if (set.page) {
        if (set.page->table)
            set.page->dirtySlots.insert(slot);
    } else {
        m_textureSetSrbsDirty = true;
    }
}

void Renderer::retargetTextureEntries(const void *source, QRhiTexture *newTexture)
{
    for (TextureSet &set : m_textureSets) {
        if (set.page) {
            const int slot = set.page->textureSlots.value(source, -1);
            if (slot >= 0 && set.entries[slot].textureId != newTexture->globalResourceId())
                updateTextureSlot(set, slot, newTexture);
            continue;
        }
        for (int e = 0; e < set.entries.size(); ++e) {
            if (set.entries[e].source == source && set.entries[e].texture
                    && set.entries[e].textureId != newTexture->globalResourceId()) {
                updateTextureSlot(set, e, newTexture);
            }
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

void Renderer::assignBindlessTextureSlot(quint32 p, bool existingOnly)
{
    const TexRef &tex = m_primTex[p];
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
    m_prims[p].kindTex = (m_prims[p].kindTex & 0x1fffu)
            | (quint32(slot) << 13) | (quint32(sampler) << 23);
}

void Renderer::assignIncrementalTextureSlot(quint32 p)
{
    if (m_shared->bindlessLayout) {
        assignBindlessTextureSlot(p);
        return;
    }
    const TexRef &tex = m_primTex[p];
    const bool checkSamplerConflicts = m_rhi->backend() == QRhi::OpenGLES2;
    int foundSet = -1, foundSlot = -1, freeSet = -1, freeSlot = -1;
    int staleSet = -1, staleSlot = -1;
    for (int s = 0; s < int(m_textureSets.size()) && foundSet < 0; ++s) {
        TextureSet &ts = m_textureSets[s];
        const bool samplerConflict = checkSamplerConflicts
                && ts.hasSamplerConflict(tex.texture, tex.sampler);
        for (int e = 0; e < ts.entries.size(); ++e) {
            if (ts.entries[e] == tex) {
                foundSet = s;
                foundSlot = e;
                break;
            }
            if (!samplerConflict && !ts.entries[e].texture && freeSet < 0) {
                freeSet = s;
                freeSlot = e;
            }
            if (tex.source && ts.entries[e].source == tex.source
                    && ts.entries[e].sampler == tex.sampler && ts.entries[e].texture
                    && staleSet < 0) {
                staleSet = s;
                staleSlot = e;
            }
        }
    }
    if (foundSet < 0 && staleSet >= 0) {
        retargetTextureEntries(tex.source, tex.texture);
        foundSet = staleSet;
        foundSlot = staleSlot;
    }
    if (foundSet < 0) {
        if (freeSet >= 0) {
            foundSet = freeSet;
            foundSlot = freeSlot;
            m_textureSets[foundSet].entries[foundSlot] = tex;
        } else {
            const TextureSet &last = m_textureSets.back();
            if (last.entries.size() >= int(texSlotsPerSet)
                    || (checkSamplerConflicts && last.hasSamplerConflict(tex.texture, tex.sampler))) {
                m_textureSets.emplace_back();
            }
            TextureSet &ts = m_textureSets.back();
            foundSet = int(m_textureSets.size()) - 1;
            foundSlot = ts.entries.size();
            ts.entries.append(tex);
            ts.refs.append(0);
        }
        m_textureSetSrbsDirty = true;
    }
    ++m_textureSets[foundSet].refs[foundSlot];
    m_primSet[p] = quint32(foundSet);
    m_prims[p].kindTex = (m_prims[p].kindTex & ~0xf00u) | (quint32(foundSlot) << 8);
}

void Renderer::assignIncrementalZ()
{
    const quint32 n = quint32(m_paintOrder.size());
    const auto renormalize = [this, n]() {
        const float zRange = 1.0f / float(n + 1);
        m_zRangeValue = zRange;
        for (quint32 k = 0; k < n; ++k) {
            const quint32 p = m_paintOrder[k];
            m_prims[p].z = 1.0f - float(k + 1) * zRange;
            m_dirtyPrims.add(p);
        }
    };

    float prevZ = 1.0f;
    quint32 k = 0;
    while (k < n) {
        const float z = m_prims[m_paintOrder[k]].z;
        if (z >= 0.0f) {
            if (z >= prevZ) {
                renormalize();
                return;
            }
            prevZ = z;
            ++k;
            continue;
        }
        quint32 j = k + 1;
        while (j < n && m_prims[m_paintOrder[j]].z < 0.0f)
            ++j;
        const float nextZ = j < n ? m_prims[m_paintOrder[j]].z : 0.0f;
        if (nextZ >= prevZ) {
            renormalize();
            return;
        }
        const float step = (prevZ - nextZ) / float(j - k + 1);
        if (step < 1e-7f) {
            renormalize();
            return;
        }
        for (quint32 i = k; i < j; ++i) {
            const quint32 p = m_paintOrder[i];
            prevZ -= step;
            m_prims[p].z = prevZ;
            m_dirtyPrims.add(p);
        }
        k = j;
    }
}

void Renderer::buildSceneFromNode(QSGNode *node, BuildContext ctx, QRhiResourceUpdateBatch *rub)
{
    if (node->isSubtreeBlocked()) {
        qCDebug(lcGpuRenderer, "blocked subtree at %p type %d", (void *) node, int(node->type()));
        return;
    }

    switch (node->type()) {
    case QSGNode::TransformNodeType: {
        QSGTransformNode *t = static_cast<QSGTransformNode *>(node);
        if (m_promotedRoots.contains(t)) {
            quint32 slot;
            const auto rit = m_nodeToRootSlot.constFind(t);
            if (rit != m_nodeToRootSlot.constEnd()) {
                slot = rit.value();
                if (ctx.rootSlot > slot) {
                    m_structuralAbort = true;
                    return;
                }
                RootInfo &root = m_roots[slot];
                root.parentSlot = ctx.rootSlot;
                root.local = ctx.local * t->matrix();
                const QMatrix4x4 abs = m_roots[ctx.rootSlot].abs * root.local;
                ctx.rootScaleChanged = false;
                if (abs != root.abs) {
                    ctx.rootScaleChanged = !sameScale(abs, root.abs);
                    root.abs = abs;
                    m_dirtyRoots.add(slot);
                }
                root.lastVisit = m_walkGeneration;
            } else {
                RootInfo root;
                root.node = t;
                root.parentSlot = ctx.rootSlot;
                root.local = ctx.local * t->matrix();
                root.abs = m_roots[ctx.rootSlot].abs * root.local;
                root.lastVisit = m_walkGeneration;
                slot = quint32(m_roots.size());
                m_roots.push_back(root);
                m_nodeToRootSlot.insert(t, slot);
                m_dirtyRoots.add(slot);
                ctx.rootScaleChanged = false;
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
        if (ctx.clipIndex == ClipUnsupported || ctx.opacity < 0.001f) {
            if (ctx.clipIndex == ClipUnsupported) {
                qCDebug(lcGpuRenderer, "skip: geometry node %p under unsupported clip", (void *) gn);
                ++m_skippedNodes;
            } else {
                m_opacityCulledNodes.insert(gn);
            }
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
                if (xformChanged || state.opacity != ctx.opacity
                        || state.clipIndex != ctx.clipIndex) {
                    memcpy(state.xform, ctx.local.constData(), 16 * sizeof(float));
                    state.opacity = ctx.opacity;
                    state.clipIndex = ctx.clipIndex;
                    state.rootIndex = ctx.rootSlot;
                    m_dirtyStates.add(span.stateIndex);
                    for (quint32 p = span.firstPrim; p < span.firstPrim + span.primCount; ++p) {
                        const bool baseOpaque = m_prims[p].kindTex & (1u << 12);
                        m_primIsOpaque[p] = baseOpaque && ctx.opacity > 0.999f ? 1 : 0;
                    }
                }
                if (scaleChanged)
                    refreshScaleDependentPrims(gn, span, ctx.local);
                for (quint32 i = 0; i < span.capacity; ++i)
                    m_paintOrder.push_back(span.firstPrim + i);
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

        QVarLengthArray<BuiltPrim, 16> built;
        const QMatrix4x4 abs = m_roots[ctx.rootSlot].abs * ctx.local;
        if (forceSlow || !buildPrimsForNode(gn, abs, rub, &built)) {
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

        const NodeStateRecord state = makeStateRecord(ctx.local, ctx.opacity,
                                                      ctx.clipIndex, ctx.rootSlot);
        const quint32 stateIndex = allocateStateSlot();
        m_states[stateIndex] = state;

        quint32 slack = 0;
        if (m_slackNodes.contains(gn)) {
            bool slackable = true;
            for (const BuiltPrim &bp : built)
                slackable &= bp.arenaTopology == ArenaTopology::None && !bp.baseOpaque;
            if (slackable)
                slack = qBound<quint32>(8, quint32(built.size()) / 2 + 8, 64);
        }

        PrimSpan span;
        span.primCount = quint32(built.size());
        span.capacity = span.primCount + slack;
        span.stateIndex = stateIndex;
        span.firstPrim = allocatePrimSlots(span.capacity);
        span.lastVisit = m_walkGeneration;
        for (quint32 bi = 0; bi < span.primCount; ++bi) {
            const BuiltPrim &bp = built[bi];
            const quint32 p = span.firstPrim + bi;
            PrimRecord prim = bp.prim;
            prim.stateIndex = stateIndex;
            prim.kindTex |= bp.baseOpaque ? (1u << 12) : 0;
            prim.z = -1.0f;
            m_prims[p] = prim;
            m_primTex[p] = bp.tex;
            m_primSet[p] = AnySet;
            m_primIsOpaque[p] = bp.baseOpaque && ctx.opacity > 0.999f ? 1 : 0;
            m_primIsCore[p] = bp.promotedCore ? 1 : 0;
            m_primSlow[p] = SlowNone;

            ArenaRef ref;
            if (bp.arenaTopology != ArenaTopology::None) {
                ref.topology = bp.arenaTopology;
                ref.family = bp.arenaFamily;
                const quint32 stride = arenaStrideFor(bp.arenaFamily);
                while (m_arenaVertexData.size() % stride != 0)
                    m_arenaVertexData.push_back(0);
                ref.firstVertex = quint32(m_arenaVertexData.size() / stride);
                ref.vertexCount = bp.arenaVertexCount;
                const size_t vbytes = size_t(bp.arenaVertexCount) * stride;
                const quint8 *vsrc = static_cast<const quint8 *>(bp.arenaVertexData);
                m_arenaVertexData.insert(m_arenaVertexData.end(), vsrc, vsrc + vbytes);
                if (vbytes > 0) {
                    m_dirtyArenaVerts.add(quint32(m_arenaVertexData.size() - vbytes),
                                          quint32(m_arenaVertexData.size() - 1));
                }
                ref.indexCount = bp.arenaIndexCount;
                if (bp.arenaIndexCount > 0) {
                    const quint32 isize = arenaIndexBytes(arenaIndexFormatFor(bp.arenaFamily));
                    while (m_arenaIndexData.size() % 4 != 0)
                        m_arenaIndexData.push_back(0);
                    ref.firstIndex = quint32(m_arenaIndexData.size() / isize);
                    if (bp.arenaIndexNarrowing) {
                        const quint32 *isrc = static_cast<const quint32 *>(bp.arenaIndexData);
                        const size_t base = m_arenaIndexData.size();
                        m_arenaIndexData.resize(base + size_t(bp.arenaIndexCount) * 2);
                        quint16 *idst = reinterpret_cast<quint16 *>(m_arenaIndexData.data() + base);
                        for (quint32 j = 0; j < bp.arenaIndexCount; ++j)
                            idst[j] = quint16(isrc[j]);
                    } else {
                        const quint8 *isrc = static_cast<const quint8 *>(bp.arenaIndexData);
                        m_arenaIndexData.insert(m_arenaIndexData.end(), isrc,
                                                isrc + bp.arenaIndexCount * isize);
                    }
                    m_dirtyArenaIndices.add(ref.firstIndex * isize,
                                            quint32(m_arenaIndexData.size() - 1));
                }
            }
            m_arenaRefs[p] = ref;
            if (m_structuralWalk && bp.tex.texture)
                assignIncrementalTextureSlot(p);
        }

        for (quint32 i = 0; i < slack; ++i) {
            const quint32 last = span.firstPrim + span.primCount - 1;
            const quint32 p = span.firstPrim + span.primCount + i;
            PrimRecord placeholder = m_prims[last];
            placeholder.rect[0] = placeholder.rect[1] = 0.0f;
            placeholder.rect[2] = placeholder.rect[3] = 0.0f;
            placeholder.color = 0;
            placeholder.extra[3] = 0.0f;
            m_prims[p] = placeholder;
            m_primTex[p] = m_primTex[last];
            m_primSet[p] = AnySet;
            m_primIsOpaque[p] = 0;
            m_primIsCore[p] = 0;
            m_arenaRefs[p] = ArenaRef();
            m_primSlow[p] = SlowNone;
            if (m_structuralWalk && m_primTex[p].texture)
                assignIncrementalTextureSlot(p);
        }
        if (m_structuralWalk) {
            m_dirtyStates.add(stateIndex);
            m_dirtyPrims.add(span.firstPrim, span.firstPrim + span.capacity - 1);
        }
        for (quint32 i = 0; i < span.capacity; ++i)
            m_paintOrder.push_back(span.firstPrim + i);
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

    for (QSGNode *child = node->firstChild(); child; child = child->nextSibling()) {
        if (m_structuralAbort)
            return;
        buildSceneFromNode(child, ctx, rub);
    }
}

void Renderer::assignZAndTextureSets()
{
    const quint32 paintCount = quint32(m_paintOrder.size());
    const float zRange = 1.0f / float(paintCount + 1);
    m_zRangeValue = zRange;
    for (quint32 k = 0; k < paintCount; ++k)
        m_prims[m_paintOrder[k]].z = 1.0f - float(k + 1) * zRange;

    m_primSet.assign(m_prims.size(), AnySet);
    if (m_shared->bindlessLayout) {
        if (m_textureSets.empty()) {
            m_textureSets.emplace_back().page = std::make_unique<BindlessPage>();
        } else {
            for (TextureSet &set : m_textureSets)
                std::fill(set.refs.begin(), set.refs.end(), 0);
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
        while (m_textureSets.size() > 1 && m_textureSets.back().page->textureSlots.isEmpty()) {
            releaseTextureSet(m_textureSets.back());
            m_textureSets.pop_back();
        }
        return;
    }

    for (TextureSet &set : m_textureSets) {
        set.entries.clear();
        set.refs.clear();
    }
    if (m_textureSets.empty())
        m_textureSets.emplace_back();
    size_t setIndex = 0;
    const bool checkSamplerConflicts = m_rhi->backend() == QRhi::OpenGLES2;
    m_textureSetSrbsDirty = true;

    for (quint32 k = 0; k < paintCount; ++k) {
        const quint32 i = m_paintOrder[k];
        const TexRef &tex = m_primTex[i];
        if (!tex.texture)
            continue;
        TextureSet *set = &m_textureSets[setIndex];
        qsizetype found = set->entries.indexOf(tex);
        if (found < 0) {
            if (set->entries.size() >= int(texSlotsPerSet)
                    || (checkSamplerConflicts && set->hasSamplerConflict(tex.texture, tex.sampler))) {
                if (++setIndex == m_textureSets.size())
                    m_textureSets.emplace_back();
                set = &m_textureSets[setIndex];
            }
            set->entries.append(tex);
            set->refs.append(0);
            found = set->entries.size() - 1;
        }
        ++set->refs[found];
        m_primSet[i] = quint32(setIndex);
        m_prims[i].kindTex = (m_prims[i].kindTex & ~0xf00u) | (quint32(found) << 8);
    }
    for (size_t i = setIndex + 1; i < m_textureSets.size(); ++i)
        delete m_textureSets[i].srb;
    m_textureSets.resize(setIndex + 1);
}

bool Renderer::hasDepthUnawareRenderNode() const
{
    if (m_nodeToSlow.isEmpty())
        return false;
    return std::any_of(m_slowElems.cbegin(), m_slowElems.cend(), [](const SlowElement &e) {
        return e.renderNode
                && !e.renderNode->flags().testFlag(QSGRenderNode::DepthAwareRendering);
    });
}

void Renderer::buildDrawList()
{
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

    const auto addPrims = [this, paintCount](bool opaquePass) {
        Run run;
        run.base = quint32(m_order.size());
        run.setIndex = quint32(m_textureSets.size() - 1);
        run.opaque = opaquePass;

        const auto flushRun = [this, &run]() {
            if (run.count > 0) {
                m_hasSubpixelRuns |= run.hasSubpixelText;
                m_runs.push_back(run);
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
            const bool newSet = primSet != AnySet && primSet != run.setIndex;
            if (topo != run.arenaTopology || family != run.arenaFamily || slow != run.slow || newSet) {
                flushRun();
                run.arenaTopology = topo;
                run.arenaFamily = family;
                run.slow = slow;
                if (newSet)
                    run.setIndex = primSet;
            }
            run.hasSubpixelText |= (m_prims[i].kindTex & 0xffu) == quint32(MaterialKind::SdfTextSubpixel);
            m_order.push_back(i);
            ++run.count;
        };

        if (opaquePass) {
            constexpr quint32 quadBucket = 0;
            constexpr quint32 arenaBase = 1;
            constexpr quint32 slowBucket = arenaBase + quint32(ArenaFamilyCount) * 2;
            static_assert(slowBucket + 1 == OpaqueBucketCount);
            auto &buckets = m_opaqueBuckets;
            for (auto &bucket : buckets)
                bucket.clear();
            for (quint32 k = paintCount; k-- > 0; ) {
                const quint32 i = m_paintOrder[k];
                if (!m_primIsOpaque[i])
                    continue;
                quint32 b;
                if (m_primSlow[i] != SlowNone)
                    b = slowBucket;
                else if (m_arenaRefs[i].topology == ArenaTopology::None)
                    b = quadBucket;
                else
                    b = arenaBase + quint32(m_arenaRefs[i].family) * 2
                            + (m_arenaRefs[i].topology == ArenaTopology::Triangles ? 1 : 0);
                buckets[b].push_back(i);
            }
            for (const auto &bucket : buckets) {
                for (quint32 i : bucket)
                    handlePrim(i);
            }
        } else {
            for (quint32 k = 0; k < paintCount; ++k) {
                const quint32 i = m_paintOrder[k];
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
}

void Renderer::classifyRunClips()
{
    const bool gles = usesGlesRecords(m_rhi);
    const bool deferQuads = !gles && canDeferQuadPipelines(m_rhi);
    const bool deferBuiltin = deferQuads && !m_noOpaquePass;
    unsigned quadRequired = 0;
    unsigned subpixelRequired = 0;
    quint64 arenaRequired = 0;
    bool simpleOpaque = deferBuiltin && canSpecializeOpaqueQuads(m_rhi) && !m_shared->bindlessLayout;
    static_assert(ArenaFamilyCount * 8 <= 64);
    for (Run &run : m_runs) {
        run.hasClips = false;
        bool simpleRun = simpleOpaque && run.opaque && !run.slow
                && run.arenaTopology == ArenaTopology::None;
        for (quint32 j = 0; j < run.count && !run.hasClips; ++j) {
            const quint32 i = m_order[run.base + j];
            if (simpleRun) {
                const auto kind = MaterialKind(m_prims[i].kindTex & 0xffu);
                simpleRun = kind == MaterialKind::FlatColor || kind == MaterialKind::Texture
                        || kind == MaterialKind::AtlasTexture;
            }
            const NodeStateRecord &state = m_states[m_prims[i].stateIndex];
            if (state.clipIndex == ClipNone)
                continue;
            if (!m_vertexClipping || run.slow || run.arenaTopology != ArenaTopology::None
                    || !mapsAabbToAabb(state.xform)
                    || !mapsAabbToAabb(m_roots[state.rootIndex].abs)) {
                run.hasClips = true;
                continue;
            }
            for (quint32 c = state.clipIndex; c != ClipNone; c = m_clips[c].parentIndex) {
                if (m_resolvedClips[c].kind != 0) {
                    run.hasClips = true;
                    break;
                }
            }
        }
        if (run.slow || (!gles && !deferBuiltin))
            continue;
        if (run.arenaTopology == ArenaTopology::None) {
            const unsigned bit = 1u << (2u * unsigned(!run.hasClips) + unsigned(!run.opaque));
            (deferBuiltin && run.hasSubpixelText ? subpixelRequired : quadRequired) |= bit;
            if (run.opaque && !run.hasClips)
                simpleOpaque &= simpleRun;
        } else if (deferBuiltin) {
            const unsigned index = unsigned(run.arenaFamily) * 8
                    + 4 * unsigned(run.arenaTopology != ArenaTopology::TriangleStrip)
                    + 2 * unsigned(run.opaque) + unsigned(!run.hasClips);
            arenaRequired |= quint64(1) << index;
        }
    }
    if (deferBuiltin && !m_runs.empty()) {
        auto &state = deferredQuadPipelines[this];
        state.resolved &= state.eligible && state.required == quadRequired
                && state.simpleOpaque == simpleOpaque
                && state.subpixelRequired == subpixelRequired && state.arenaRequired == arenaRequired;
        state.eligible = true;
        state.required = quadRequired;
        state.simpleOpaque = simpleOpaque;
        state.subpixelRequired = subpixelRequired;
        state.arenaRequired = arenaRequired;
    } else if (deferQuads) {
        if (const auto it = deferredQuadPipelines.find(this); it != deferredQuadPipelines.end()) {
            it->second.eligible = false;
            it->second.resolved = false;
        }
    }
    if (gles) {
        auto &records = glesRecords[this];
        records.requiredPipelines = quadRequired;
        records.classifyMaterials(m_order, m_prims, m_primIsOpaque);
        const bool compactClip = records.sceneIsCompact && (quadRequired & 3u);
        records.usesScissor = (records.sceneIsBasic || compactClip)
                && mapsAabbToAabb(projectionMatrixWithNativeNDC(0));
        records.shaderClipRuns.clear();
        QBitArray shaderClipStates;
        if (records.usesScissor) {
            const auto canScissor = [this](const Run &run) {
                const auto clipFor = [this](quint32 index) {
                    return m_states[m_prims[m_order[index]].stateIndex].clipIndex;
                };
                const quint32 clip = clipFor(run.base);
                int depth = 0;
                for (quint32 i = clip; i != ClipNone; i = m_resolvedClips[i].parentIndex) {
                    if (++depth > 32 || m_resolvedClips[i].kind != 0 || !m_clips[i].rectangular
                            || m_resolvedClipDeviceRects[i].isEmpty())
                        return false;
                }
                for (quint32 j = 1; j < run.count; ++j) {
                    if (clipFor(run.base + j) != clip)
                        return false;
                }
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
                    for (quint32 j = 0; j < run.count; ++j)
                        shaderClipStates.setBit(m_prims[m_order[run.base + j]].stateIndex);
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
    m_arenaIndirectData.clear();
    m_arenaSpans.clear();
    if (!m_arenaMdiEnabled || m_arenaVertexData.empty())
        return;

    const auto append = [this](const void *data, size_t size) {
        const quint8 *p = static_cast<const quint8 *>(data);
        m_arenaIndirectData.insert(m_arenaIndirectData.end(), p, p + size);
    };

    for (Run &run : m_runs) {
        run.firstArenaSpan = quint32(m_arenaSpans.size());
        run.arenaSpanCount = 0;
        if (run.slow || run.arenaTopology == ArenaTopology::None)
            continue;
        ArenaSpan span;
        bool open = false;
        for (quint32 j = 0; j < run.count; ++j) {
            const quint32 primIndex = m_order[run.base + j];
            const ArenaRef &ref = m_arenaRefs[primIndex];
            const bool indexed = ref.indexCount > 0;
            if (!open || span.indexed != indexed) {
                if (open)
                    m_arenaSpans.push_back(span);
                span.byteOffset = quint32(m_arenaIndirectData.size());
                span.count = 0;
                span.indexed = indexed;
                span.family = run.arenaFamily;
                span.topology = run.arenaTopology;
                open = true;
            }
            if (indexed) {
                const QRhiIndexedIndirectDrawCommand cmd
                        { ref.indexCount, 1, ref.firstIndex, qint32(ref.firstVertex), primIndex };
                append(&cmd, sizeof(cmd));
            } else {
                const QRhiIndirectDrawCommand cmd
                        { ref.vertexCount, 1, ref.firstVertex, primIndex };
                append(&cmd, sizeof(cmd));
            }
            ++span.count;
        }
        if (open)
            m_arenaSpans.push_back(span);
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
    m_prims.clear();
    m_primTex.clear();
    m_primSet.clear();
    m_paintOrder.clear();
    m_primIsOpaque.clear();
    m_primIsCore.clear();
    m_arenaRefs.clear();
    m_primSlow.clear();
    m_arenaVertexData.clear();
    m_arenaIndexData.clear();
    m_gradientStopData.clear();
    QVarLengthArray<std::unique_ptr<QRhiShaderResourceBindings>, 8> oldBindings;
    oldBindings.reserve(qsizetype(m_slowElems.size()));
    for (SlowElement &e : m_slowElems)
        oldBindings.emplace_back(std::exchange(e.srb, nullptr));
    m_slowElems.clear();
    m_slowVertexData.clear();
    m_slowIndexData.clear();
    m_slowUbufBytes = 0;
    m_nodeToSlow.clear();
    m_states.clear();
    m_clips.clear();
    m_clipNodeToIndex.clear();
    m_clipChainHasNonAabb.clear();
    m_clipChainHasNonRect.clear();
    m_roots.clear();
    m_roots.push_back(RootInfo());
    m_nodeToPrim.clear();
    m_nodeToRootSlot.clear();
    m_opacityCulledNodes.clear();
    m_skippedNodes = 0;
    m_freeSpans.clear();
    m_freeStates.clear();
    m_livePrimSlots = 0;
    m_arenaWasteBytes = 0;
    m_gradientWasteWords = 0;
    m_structuralWalk = false;
    m_structuralAbort = false;
    ++m_walkGeneration;

    if (qEnvironmentVariableIsSet("QSG_GPU_DUMP"))
        QSGNodeDumper::dump(rootNode());
    if (renderTarget().multiViewCount < 2)
        buildSceneFromNode(rootNode(), BuildContext(), rub);
    else
        qCWarning(lcGpuRenderer, "Multiview render targets are not supported; no content rendered");

    if (m_slowUbuf && m_slowUbufBytes <= m_slowUbuf->size()) {
        const size_t count = std::min(m_slowElems.size(), size_t(oldBindings.size()));
        for (size_t i = 0; i < count; ++i) {
            auto &srb = oldBindings[qsizetype(i)];
            SlowElement &e = m_slowElems[i];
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
    buildDrawList();
    buildArenaIndirectData();
    syncRootMatrixData();
    resolveClips();

    m_needsFullRebuild = false;
    m_needsStructuralUpdate = false;
    m_fullUploadPending = true;
    m_drawListUploadPending = false;
    m_dirtyStateRoots.clear();
    m_dirtyPrimNodes.clear();
    m_dirtyPrims.reset();
    m_dirtyStates.reset();
    m_dirtyRoots.reset();

    if (m_skippedNodes != m_lastLoggedSkippedNodes) {
        if (m_skippedNodes > 0) {
            qCDebug(lcGpuRenderer,
                    "%d node(s) with unsupported geometry/material/clip skipped this frame",
                    m_skippedNodes);
        }
        m_lastLoggedSkippedNodes = m_skippedNodes;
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
    if (!m_slowElems.empty() || fragmented || m_nodeToPrim.isEmpty()
            || renderTarget().multiViewCount >= 2) {
        rebuildScene(rub);
        return;
    }

    ++m_walkGeneration;
    m_structuralAbort = false;
    m_structuralWalk = true;
    m_paintOrder.clear();
    m_opacityCulledNodes.clear();
    m_clips.clear();
    m_clipNodeToIndex.clear();
    m_clipChainHasNonAabb.clear();
    m_clipChainHasNonRect.clear();
    m_skippedNodes = 0;

    buildSceneFromNode(rootNode(), BuildContext(), rub);
    m_structuralWalk = false;
    if (m_structuralAbort) {
        qCDebug(lcGpuRenderer, "structural walk fell back to a full rebuild");
        rebuildScene(rub);
        return;
    }

    for (auto it = m_nodeToPrim.begin(); it != m_nodeToPrim.end(); ) {
        if (it.value().lastVisit != m_walkGeneration) {
            freeSpan(it.value());
            it = m_nodeToPrim.erase(it);
        } else {
            ++it;
        }
    }
    for (auto it = m_nodeToRootSlot.begin(); it != m_nodeToRootSlot.end(); ) {
        if (m_roots[it.value()].lastVisit != m_walkGeneration) {
            m_roots[it.value()].node = nullptr;
            it = m_nodeToRootSlot.erase(it);
        } else {
            ++it;
        }
    }

    assignIncrementalZ();
    buildDrawList();
    buildArenaIndirectData();
    syncRootMatrixData();
    if (m_clips.empty()) {
        m_resolvedClips.clear();
    } else if (!resolveClips()) {
        rebuildScene(rub);
        return;
    }
    m_clipsNeedResolveUpload = true;

    m_needsStructuralUpdate = false;
    m_drawListUploadPending = true;
    m_dirtyStateRoots.clear();
    m_dirtyPrimNodes.clear();
    qCDebug(lcGpuRenderer, "structural update: %d live spans, %d free spans, %d ordered prims",
            int(m_nodeToPrim.size()), int(m_freeSpans.size()), int(m_paintOrder.size()));
}

bool Renderer::computeInheritedState(QSGNode *node, quint32 *rootSlot, QMatrix4x4 *local,
                                     float *opacity) const
{
    QVarLengthArray<QSGNode *, 32> chain;
    QSGNode *n = node;
    while (n && n != rootNode()) {
        chain.append(n);
        n = n->parent();
    }
    if (!n)
        return false;

    *rootSlot = 0;
    *local = QMatrix4x4();
    *opacity = 1.0f;

    qsizetype restartAfter = -1;
    for (qsizetype i = 0; i < chain.size(); ++i) {
        if (chain[i]->type() == QSGNode::OpacityNodeType)
            *opacity *= static_cast<QSGOpacityNode *>(chain[i])->opacity();
        if (restartAfter < 0 && chain[i]->type() == QSGNode::TransformNodeType) {
            const auto it = m_nodeToRootSlot.constFind(chain[i]);
            if (it != m_nodeToRootSlot.constEnd()) {
                restartAfter = i;
                *rootSlot = it.value();
            }
        }
    }

    for (qsizetype i = (restartAfter >= 0 ? restartAfter : chain.size()) - 1; i >= 0; --i) {
        QSGNode *ancestor = chain[i];
        if (ancestor->type() == QSGNode::TransformNodeType) {
            QSGTransformNode *t = static_cast<QSGTransformNode *>(ancestor);
            if (!t->matrix().isIdentity())
                *local = *local * t->matrix();
        }
    }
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
    if (c.local == local)
        return;
    c.local = local;
    if (m_clipPatched.size() != m_clips.size())
        m_clipPatched.assign(m_clips.size(), 0);
    m_clipPatched[clipIndex] = 1;
    m_anyClipPatched = true;
}

bool Renderer::finishStatePatches()
{
    bool rootsChanged = false;
    if (!m_pendingRootPatches.empty()) {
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
            if (mapsAabbToAabb(root.abs) != mapsAabbToAabb(abs))
                m_runClipsStale = true;
            const bool scaleChanged = !sameScale(root.abs, abs);
            root.abs = abs;
            memcpy(m_rootMatrixData.data() + s * 16, abs.constData(), 16 * sizeof(float));
            m_dirtyRoots.add(s);
            m_rootChanged[s] = 1;
            rootsChanged = true;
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

    if (!rootsChanged && !m_anyClipPatched)
        return true;
    const bool ok = m_clips.empty() || resolvePatchedClips(rootsChanged);
    if (m_anyClipPatched) {
        std::fill(m_clipPatched.begin(), m_clipPatched.end(), 0);
        m_anyClipPatched = false;
    }
    return ok;
}

void Renderer::discardStatePatches()
{
    m_pendingRootPatches.clear();
    if (m_anyClipPatched) {
        std::fill(m_clipPatched.begin(), m_clipPatched.end(), 0);
        m_anyClipPatched = false;
    }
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
            const auto it = m_nodeToPrim.constFind(gn);
            if (it != m_nodeToPrim.constEnd()
                    && m_states[it.value().stateIndex].rootIndex == rootSlot) {
                refreshScaleDependentPrims(gn, it.value(),
                                           xformMatrix(m_states[it.value().stateIndex].xform));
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
        const auto it = m_nodeToRootSlot.constFind(t);
        if (it != m_nodeToRootSlot.constEnd()) {
            patchRootMatrix(it.value(), local * t->matrix());
            combined = QMatrix4x4();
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
    case QSGNode::RenderNodeType: {
        const auto it = m_nodeToSlow.constFind(node);
        if (it != m_nodeToSlow.constEnd()) {
            SlowElement &e = m_slowElems[it.value()];
            NodeStateRecord &state = m_states[e.stateIndex];
            memcpy(state.xform, local.constData(), 16 * sizeof(float));
            state.opacity = opacity;
            e.needsPrepare = true;
        }
        break;
    }
    case QSGNode::GeometryNodeType: {
        QSGGeometryNode *gn = static_cast<QSGGeometryNode *>(node);
        const auto it = m_nodeToPrim.constFind(gn);
        if (it != m_nodeToPrim.constEnd()) {
            const PrimSpan span = it.value();
            for (quint32 p = span.firstPrim; p < span.firstPrim + span.primCount; ++p) {
                const bool baseOpaque = m_prims[p].kindTex & (1u << 12);
                const bool opaque = baseOpaque && opacity > 0.999f;
                if (opaque != bool(m_primIsOpaque[p])) {
                    if (opacity < 0.001f || span.primCount != 1 || m_primIsCore[p]
                            || m_arenaRefs[p].topology != ArenaTopology::None
                            || (m_prims[p].kindTex & 0xffu) != quint32(MaterialKind::FlatColor))
                        return false;
                    m_primIsOpaque[p] = opaque;
                    m_drawListUploadPending = true;
                }
            }
            if (m_primSlow[span.firstPrim] != SlowNone)
                m_slowElems[m_primSlow[span.firstPrim]].needsPrepare = true;
            NodeStateRecord &state = m_states[span.stateIndex];
            if (state.clipIndex != ClipNone
                    && mapsAabbToAabb(state.xform) != mapsAabbToAabb(local)) {
                m_runClipsStale = true;
            }
            const bool scaleChanged = stateChangeAffectsScale(
                    m_prims[span.firstPrim].kindTex & 0xffu, state.xform, local);
            memcpy(state.xform, local.constData(), 16 * sizeof(float));
            state.opacity = opacity;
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
        return nodeUpdater()->isNodeBlocked(gn, rootNode());
    }

    const PrimSpan span = it.value();
    const NodeStateRecord &state = m_states[span.stateIndex];
    const quint32 first = span.firstPrim;
    const bool gles = usesGlesOrderBuffer(m_orderBuf);
    const quint32 oldKindTex = m_prims[first].kindTex;
    if (span.primCount == 1 && (oldKindTex & 0xffu) == quint32(MaterialKind::FlatColor)
            && !m_primIsCore[first] && m_primSlow[first] == SlowNone
            && m_arenaRefs[first].topology == ArenaTopology::None
            && patchPlainRect(*gn, m_prims[first], m_dirtyPrims, first)) {
        if (oldKindTex != m_prims[first].kindTex && state.opacity > 0.999f) {
            m_primIsOpaque[first] = bool(m_prims[first].kindTex & (1u << 12));
            m_drawListUploadPending = true;
        }
        return true;
    }

    if (m_primSlow[first] != SlowNone) {
        SlowElement &e = m_slowElems[m_primSlow[first]];
        if (!e.node)
            return false;
        const QSGGeometry *g = e.node->geometry();
        if (e.vertexCount == 4 && g->vertexCount() == 4
                && typeid(*gn) == typeid(QSGDefaultInternalRectangleNode)
                && (state.clipIndex == ClipNone || !m_clipChainHasNonRect[state.clipIndex])
                && !static_cast<QSGDefaultInternalRectangleNode *>(gn)->hasGradient()) {
            QVarLengthArray<BuiltPrim, 16> quads;
            const QMatrix4x4 abs = m_roots[state.rootIndex].abs * xformMatrix(state.xform);
            if (buildPrimsForNode(gn, abs, rub, &quads) && !quads.isEmpty())
                return false;
        }
        QRhiGraphicsPipeline::Topology topology;
        if (!slowTopology(g->drawingMode(), &topology))
            return false;
        if (slowShaderFor(e.node->activeMaterial()) != e.shader)
            return false;
        const quint32 vbytes = quint32(g->vertexCount()) * quint32(g->sizeOfVertex());
        const auto indexFormat = slowIndexFormat(*g);
        const quint32 ibytes = quint32(g->indexCount()) * arenaIndexBytes(indexFormat);
        if (vbytes > e.vbCapacity || ibytes > e.ibCapacity)
            return false;
        if (vbytes > 0) {
            memcpy(m_slowVertexData.data() + e.vbOffset, g->vertexData(), vbytes);
            m_dirtySlowVerts.add(e.vbOffset, e.vbOffset + vbytes - 1);
        }
        e.vertexCount = quint32(g->vertexCount());
        e.indexCount = quint32(g->indexCount());
        e.indexFormat = indexFormat;
        if (ibytes > 0) {
            copySlowIndices(m_slowIndexData.data() + e.ibOffset, *g, ibytes);
            m_dirtySlowIndices.add(e.ibOffset, e.ibOffset + ibytes - 1);
        }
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
    if (!buildPrimsForNode(gn, abs, rub, &built))
        return false;
    const quint32 capacity = qMax(span.capacity, span.primCount);
    if (quint32(built.size()) != span.primCount
            && quint32(built.size()) > capacity) {
        m_slackNodes.insert(gn);
        qCDebug(lcGpuRenderer, "patch fail %p: prim count %d -> %d (capacity %d)",
                (void *) gn, int(span.primCount), int(built.size()), int(capacity));
        return false;
    }

    DirtyRange gradientInPlace{ 1024 };
    size_t droppedNewStopWords = 0;
    bool keepsNewStops = false;
    for (quint32 i = 0; i < quint32(built.size()); ++i) {
        const quint32 p = span.firstPrim + i;
        const BuiltPrim &bp = built[i];
        const quint32 subpixelKind = quint32(MaterialKind::SdfTextSubpixel);
        if ((bp.prim.kindTex == subpixelKind) != ((m_prims[p].kindTex & 0xffu) == subpixelKind))
            return false;
        if (!(bp.tex == m_primTex[p]) || bp.tex.source != m_primTex[p].source) {
            if (bp.tex.source && bp.tex.source == m_primTex[p].source
                    && bp.tex.sampler == m_primTex[p].sampler) {
                retargetTextureEntries(bp.tex.source, bp.tex.texture);
                m_primTex[p] = bp.tex;
            } else {
                qCDebug(lcGpuRenderer, "patch fail %p: texture %p -> %p", (void *) gn,
                        (void *) m_primTex[p].texture, (void *) bp.tex.texture);
                return false;
            }
        }
        if (quint8(bp.baseOpaque && state.opacity > 0.999f) != m_primIsOpaque[p]
                || bp.promotedCore != bool(m_primIsCore[p]))
            return false;
        const ArenaRef &ref = m_arenaRefs[p];
        if (bp.arenaTopology != ref.topology
                || bp.arenaVertexCount != ref.vertexCount
                || bp.arenaIndexCount != ref.indexCount) {
            return false;
        }

        if (bp.arenaTopology != ArenaTopology::None) {
            if (bp.arenaFamily != ref.family)
                return false;
            const quint32 stride = arenaStrideFor(ref.family);
            const size_t vbytes = size_t(bp.arenaVertexCount) * stride;
            const size_t vOfs = size_t(ref.firstVertex) * stride;
            memcpy(m_arenaVertexData.data() + vOfs, bp.arenaVertexData, vbytes);
            if (vbytes > 0)
                m_dirtyArenaVerts.add(quint32(vOfs), quint32(vOfs + vbytes - 1));
            if (bp.arenaIndexCount > 0) {
                const quint32 isize = arenaIndexBytes(arenaIndexFormatFor(ref.family));
                if (bp.arenaIndexNarrowing) {
                    const quint32 *isrc = static_cast<const quint32 *>(bp.arenaIndexData);
                    quint16 *idst = reinterpret_cast<quint16 *>(
                            m_arenaIndexData.data() + ref.firstIndex * isize);
                    for (quint32 j = 0; j < bp.arenaIndexCount; ++j)
                        idst[j] = quint16(isrc[j]);
                } else {
                    memcpy(m_arenaIndexData.data() + ref.firstIndex * isize, bp.arenaIndexData,
                           bp.arenaIndexCount * isize);
                }
                m_dirtyArenaIndices.add(ref.firstIndex * isize,
                                        (ref.firstIndex + bp.arenaIndexCount) * isize - 1);
            }
        }

        PrimRecord &prim = m_prims[p];
        PrimRecord updated = bp.prim;
        const size_t oldStopWords = prim.gradientStopWords();
        const size_t newStopWords = updated.gradientStopWords();
        if (newStopWords > 0 && newStopWords == oldStopWords) {
            const quint32 oldFirst = (gradientRef(prim) >> 9) * 4;
            const quint32 newFirst = (gradientRef(updated) >> 9) * 4;
            quint32 *dst = m_gradientStopData.data() + oldFirst;
            const quint32 *src = m_gradientStopData.data() + newFirst;
            if (memcmp(dst, src, newStopWords * 4) != 0) {
                memcpy(dst, src, newStopWords * 4);
                gradientInPlace.add(oldFirst, oldFirst + quint32(newStopWords) - 1);
            }
            setGradientRef(&updated, ((oldFirst / 4) << 9) | (gradientRef(updated) & 0x1ffu));
            droppedNewStopWords += newStopWords;
        } else {
            m_gradientWasteWords += oldStopWords;
            keepsNewStops |= newStopWords > 0;
        }

        const quint32 slotBits = prim.kindTex & ~(0xffu | (1u << 12));
        const float z = prim.z;
        if ((prim.kindTex & 0xffu) != (updated.kindTex & 0xffu)
                && (gles || (m_primIsOpaque[p] && canSpecializeOpaqueQuads(m_rhi))))
            m_runClipsStale = true;
        prim = updated;
        prim.stateIndex = span.stateIndex;
        prim.kindTex = (prim.kindTex & 0xffu) | slotBits | (bp.baseOpaque ? (1u << 12) : 0);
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
    if (state.clipIndex != ClipNone || state.opacity != opacity)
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
    if (needsWalk) {
        structuralUpdateScene(rub);
        return;
    }

    for (QSGGeometryNode *gn : std::as_const(m_dirtyPrimNodes)) {
        if (!patchGeometryNode(gn, rub)) {
            qCDebug(lcGpuRenderer, "in-loop structural update: geometry patch failed for %p",
                    static_cast<void *>(gn));
            structuralUpdateScene(rub);
            return;
        }
    }

    struct Inherited {
        QMatrix4x4 local;
        float opacity;
        quint32 rootSlot;
        bool reachable;
    };
    QSGNode *lastParent = nullptr;
    Inherited last{};
    bool haveLast = false;
    QHash<QSGNode *, Inherited> otherParents;

    for (QSGNode *node : std::as_const(m_dirtyStateRoots)) {
        if (node->type() == QSGNode::ClipNodeType) {
            const auto *clip = static_cast<const QSGClipNode *>(node);
            const quint32 i = m_clipNodeToIndex.value(clip, ClipNone);
            const QRectF rect = clip->clipRect();
            if (i < m_resolvedClips.size() && m_clips[i].rectangular && clip->isRectangular()
                    && m_resolvedClips[i].kind == 0
                    && memcmp(&m_clips[i].bbox, &rect, sizeof(rect)) == 0) {
                continue;
            }
            discardStatePatches();
            structuralUpdateScene(rub);
            return;
        }
        QSGNode *parent = node->parent();
        if (!haveLast || parent != lastParent) {
            if (haveLast)
                otherParents.insert(lastParent, last);
            const auto it = otherParents.constFind(parent);
            if (it != otherParents.constEnd()) {
                last = it.value();
            } else {
                last.reachable = computeInheritedState(parent, &last.rootSlot, &last.local,
                                                       &last.opacity);
            }
            lastParent = parent;
            haveLast = true;
        }
        if (!last.reachable)
            continue;
        const QMatrix4x4 &local = last.local;
        const float opacity = last.opacity;

        if (node->type() == QSGNode::TransformNodeType) {
            auto *transform = static_cast<QSGTransformNode *>(node);
            const auto rootIt = m_nodeToRootSlot.constFind(transform);
            if (rootIt != m_nodeToRootSlot.constEnd()) {
                patchRootMatrix(rootIt.value(), local * transform->matrix());
                continue;
            }
            if (patchFlatQuadTransform(transform, local, opacity))
                continue;
        }

        if (!patchStateSubtree(node, local, opacity)) {
            qCDebug(lcGpuRenderer, "state patch failed for node %p type %d; structural update",
                    (void *) node, int(node->type()));
            discardStatePatches();
            structuralUpdateScene(rub);
            return;
        }
    }

    if (!finishStatePatches()) {
        qCDebug(lcGpuRenderer, "clip resolution after state patches failed; structural update");
        discardStatePatches();
        structuralUpdateScene(rub);
        return;
    }

    if (m_drawListUploadPending) {
        buildDrawList();
        buildArenaIndirectData();
    }
    m_dirtyStateRoots.clear();
    m_dirtyPrimNodes.clear();
}

static bool ensureBufferCapacity(QRhi *rhi, QRhiBuffer *&buf, QRhiBuffer::Type type,
                                 QRhiBuffer::UsageFlags usage, quint32 neededSize, bool &changed)
{
    const quint32 currentSize = buf ? buf->size() : 0;
    if (currentSize && currentSize >= neededSize)
        return true;

    quint64 newSize = qMax(currentSize, 256u);
    while (newSize < neededSize)
        newSize += newSize / 2 + 64;
    const quint64 sizeMask = usage.testFlag(QRhiBuffer::StorageBuffer) ? 3 : 0;
    constexpr quint64 maxSize = std::numeric_limits<quint32>::max();
    if (newSize > (maxSize & ~sizeMask))
        newSize = neededSize;
    newSize = (newSize + sizeMask) & ~sizeMask;
    if (newSize > maxSize) {
        qCWarning(lcGpuRenderer, "GPU renderer buffer size exceeds QRhi limits");
        return false;
    }

    const auto size = quint32(newSize);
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

    const QShader cs = QSGMaterialShaderPrivate::loadShader(
            QLatin1String(":/qt-project.org/scenegraph/shaders_ng/gpu/cull_bindless.comp.qsb"));
    std::unique_ptr<QRhiComputePipeline> pipeline(shared->rhi->newComputePipeline());
    pipeline->setShaderStage({ QRhiShaderStage::Compute, cs });
    pipeline->setShaderResourceBindings(table.get());
    if (pipeline->create()) {
        shared->bindlessCullPipeline = pipeline.release();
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
    const bool gles = usesGlesRecords(m_rhi);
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
    if (viewDataChanged && !m_clips.empty() && !m_clipsNeedResolveUpload) {
        if (!resolveClips())
            return false;
        m_runClipsStale = true;
    }
    if (m_runClipsStale)
        classifyRunClips();

    if (m_cullEnabled && (m_fullUploadPending || m_drawListUploadPending)) {
        quint32 remaining = m_cullThreshold;
        bool active = false;
        for (const Run &run : m_runs) {
            if (run.slow || run.arenaTopology != ArenaTopology::None || !run.count)
                continue;
            if (run.count >= remaining) {
                active = true;
                break;
            }
            remaining -= run.count;
        }
        if (active != m_cullActive) {
            m_cullActive = active;
            if (m_shared->cullTableOwner == this)
                m_shared->cullTableOwner = nullptr;
            m_textureSetSrbsDirty = true;
        }
        if (!m_cullActive) {
            m_hasCullableRuns = false;
            m_cullChunkCount = 0;
        }
    }

    const quint32 primBytes = quint32(m_prims.size() * sizeof(PrimRecord));
    const quint32 stateBytes = quint32(m_states.size() * sizeof(NodeStateRecord));
    const quint32 orderBytes = quint32(m_order.size() * sizeof(quint32));
    const quint32 orderBufferBytes = m_shared->bindlessLayout ? ((orderBytes + 15u) & ~15u) : orderBytes;
    const quint32 clipBytes = quint32(m_resolvedClips.size() * sizeof(ResolvedClip));
    const quint32 rootBytes = quint32(m_roots.size() * 16 * sizeof(float));

    auto resetOnFailure = qScopeGuard([this] { releaseCachedResources(); });
    bool srbInvalid = false;
    const auto ensureStorage = [&](QRhiBuffer *&buf, quint32 size, DirtyRange *dirty = nullptr,
                                   quint32 stride = 1) {
        bool changed = false;
        if (!ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static,
                                  QRhiBuffer::StorageBuffer, size, changed))
            return false;
        srbInvalid |= changed;
        if (changed && dirty && size)
            dirty->add(0, size / stride - 1);
        return true;
    };
    if (!ensureStorage(m_primBuf, primBytes, &m_dirtyPrims, sizeof(PrimRecord))
            || !ensureStorage(m_stateBuf, stateBytes, &m_dirtyStates, sizeof(NodeStateRecord))
            || !ensureBufferCapacity(m_rhi, m_orderBuf, QRhiBuffer::Static,
                                     gles ? QRhiBuffer::VertexBuffer : QRhiBuffer::StorageBuffer,
                                     orderBufferBytes, srbInvalid)
            || !ensureStorage(m_gradientBuf, quint32(qMax<size_t>(2, m_gradientStopData.size())) * 4,
                              &m_dirtyGradientWords, sizeof(quint32))) {
        return false;
    }
    GlesVertexRecords *records = nullptr;
    if (gles) {
        records = &glesRecords[this];
        const auto ensureRecords = [&](auto &texture, size_t count, int stride, DirtyRange &dirty) {
            bool changed = false;
            if (!ensureRecordTexture(m_rhi, texture, count, stride, changed))
                return false;
            srbInvalid |= changed;
            if (changed && count)
                dirty.add(0, quint32(count - 1));
            return true;
        };
        if (!ensureRecords(records->prims, m_prims.size(), sizeof(PrimRecord), m_dirtyPrims)
                || !ensureRecords(records->states, m_states.size(), sizeof(NodeStateRecord), m_dirtyStates)
                || !ensureRecords(records->roots, m_roots.size(), 16 * sizeof(float), m_dirtyRoots)) {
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
    if (m_cullEnabled && m_cullActive) {
        ensureBindlessCullPipeline(m_shared);
        const quint32 indirectBytes =
                quint32(qMax<size_t>(1, m_runs.size())) * sizeof(QRhiIndirectDrawCommand);
        const quint32 chunkBytes = (quint32(m_runs.size()) + orderBytes / 1024 + 1) * 4;
        if (!ensureStorage(m_culledOrderBuf, orderBufferBytes)
                || !ensureBufferCapacity(m_rhi, m_indirectBuf, QRhiBuffer::Static,
                                         QRhiBuffer::StorageBuffer | QRhiBuffer::IndirectBuffer,
                                         indirectBytes, srbInvalid)
                || !ensureStorage(m_cullRunBuf, quint32(qMax<size_t>(1, m_runs.size())) * 16)
                || !ensureBufferCapacity(m_rhi, m_cullUbuf,
                                         m_shared->cullTable ? QRhiBuffer::Static : QRhiBuffer::Dynamic,
                                         QRhiBuffer::UniformBuffer, 80, srbInvalid)
                || !ensureStorage(m_cullScratchBuf, orderBytes)
                || !ensureStorage(m_cullChunkBuf, chunkBytes)) {
            return false;
        }
    }
    if (!ensureStorage(m_clipBuf, clipBytes, &m_dirtyClips, sizeof(ResolvedClip))
            || (!gles && !ensureStorage(m_rootBuf, rootBytes, &m_dirtyRoots, 16 * sizeof(float)))
            || !ensureBufferCapacity(m_rhi, m_viewUbuf,
                                     m_shared->bindlessLayout ? QRhiBuffer::Static : QRhiBuffer::Dynamic,
                                     QRhiBuffer::UniformBuffer, 80, srbInvalid)) {
        return false;
    }
    const auto ensureDrawBuffer = [&](QRhiBuffer *&buf, QRhiBuffer::UsageFlag usage,
                                      size_t size, DirtyRange &dirty) {
        if (!size)
            return true;
        bool changed = false;
        if (size > std::numeric_limits<quint32>::max()
                || !ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static, usage, quint32(size), changed))
            return false;
        if (changed)
            dirty.add(0, quint32(size - 1));
        return true;
    };
    const size_t slowVertexBytes = qMax(m_slowVertexData.size(), m_slowElems.empty() ? size_t{0} : size_t{1});
    bool instanceBufferChanged = false;
    if ((!m_arenaIndirectData.empty()
         && !ensureBufferCapacity(m_rhi, m_arenaIndirectBuf, QRhiBuffer::Static, QRhiBuffer::IndirectBuffer,
                                  quint32(m_arenaIndirectData.size()), m_drawListUploadPending))
            || !ensureDrawBuffer(m_arenaVbuf, QRhiBuffer::VertexBuffer, m_arenaVertexData.size(), m_dirtyArenaVerts)
            || !ensureDrawBuffer(m_arenaIbuf, QRhiBuffer::IndexBuffer, m_arenaIndexData.size(), m_dirtyArenaIndices)
            || !ensureDrawBuffer(m_slowVbuf, QRhiBuffer::VertexBuffer, slowVertexBytes, m_dirtySlowVerts)
            || !ensureDrawBuffer(m_slowIbuf, QRhiBuffer::IndexBuffer, m_slowIndexData.size(), m_dirtySlowIndices)
            || (!m_arenaVertexData.empty()
                && !ensureBufferCapacity(m_rhi, m_arenaInstanceBuf, QRhiBuffer::Static,
                                         QRhiBuffer::VertexBuffer,
                                         quint32(m_prims.size()) * sizeof(quint32),
                                         instanceBufferChanged))) {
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
        const quint32 white = 0xffffffffu;
        QRhiTextureUploadDescription desc(
                QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(&white, 4)));
        rub->uploadTexture(newDummyTexture.get(), desc);
        m_shared->dummyTexture = newDummyTexture.release();
    }

    if (QRhiResourceUpdateBatch *glyphBatch = m_context->maybeGlyphCacheResourceUpdates()) {
        rub->merge(glyphBatch);
        m_context->resetGlyphCacheResources();
    }

    const auto upload = [rub, full = m_fullUploadPending]<typename T>(
            QRhiBuffer *buf, const std::vector<T> &data, DirtyRange &dirty, quint32 width = 1) {
        if (data.empty())
            return;
        if (full) {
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
    m_dirtyGradientWords.reset();

    const bool uploadDrawList = m_fullUploadPending || m_drawListUploadPending;
    m_arenaIcbsStale |= uploadDrawList;
#if defined(Q_OS_ANDROID)
    std::vector<OpaqueInterior> *interiors = nullptr;
    if (records) {
        interiors = &records->interiors;
    } else if (m_rhi->backend() == QRhi::Vulkan && !m_tiledEnabled && !m_shared->bindlessLayout) {
        const auto it = deferredQuadPipelines.find(this);
        if (it != deferredQuadPipelines.end())
            interiors = &it->second.interiors;
    }
    if (interiors && uploadDrawList) {
        size_t count = 0;
        for (quint32 p : m_paintOrder) {
            if (!p || !m_primIsCore[p])
                continue;
            if (count == interiors->size())
                interiors->push_back({ p });
            else if ((*interiors)[count].index != p)
                (*interiors)[count] = { p };
            ++count;
        }
        interiors->resize(count);
    }
    if (interiors && !interiors->empty() && (uploadDrawList || viewDataChanged
            || m_dirtyPrims.isValid() || m_dirtyStates.isValid() || m_dirtyRoots.isValid()
            || m_clipsNeedResolveUpload || m_dirtyClips.isValid()
            || renderTarget().rt->sampleCount() != m_pipelineSampleCount)) {
        const bool eligible = renderTarget().rt->sampleCount() == 1 && renderTarget().multiViewCount < 2
                && mapsAabbToAabb(viewData.projection) && viewData.projection[8] == 0
                && viewData.projection[9] == 0 && viewData.pixelSize[0] > 0 && viewData.pixelSize[1] > 0
                && std::abs(viewData.projection[0]) >= viewData.pixelSize[0]
                && std::abs(viewData.projection[5]) >= viewData.pixelSize[1];
        for (auto &entry : *interiors) {
            auto &core = m_prims[entry.index];
            const auto &shape = m_prims[entry.index - 1];
            const auto &state = m_states[core.stateIndex];
            const bool simpleClip = state.clipIndex == ClipNone || !m_clipChainHasNonAabb[state.clipIndex];
            const float inset = shape.extra[0] + 0.75f;
            const int a = eligible && simpleClip
                    ? interiorAxis(shape, core, state, m_roots[state.rootIndex].abs, inset) : -1;
            if (std::exchange(entry.axis, a) != a)
                m_dirtyPrims.add(entry.index);
            if (a >= 0) {
                entry.start = std::exchange(core.rect[a], shape.rect[a] + inset);
                entry.size = std::exchange(core.rect[a + 2], shape.rect[a + 2] - 2 * inset);
            }
        }
    } else {
        interiors = nullptr;
    }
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
#if defined(Q_OS_ANDROID)
    if (interiors) {
        for (const auto &entry : *interiors) {
            if (entry.axis >= 0) {
                auto &core = m_prims[entry.index];
                core.rect[entry.axis] = entry.start;
                core.rect[entry.axis + 2] = entry.size;
            }
        }
    }
#endif
    if (uploadDrawList && orderBytes)
        rub->uploadStaticBuffer(m_orderBuf, 0, orderBytes, m_order.data());
    if (!gles)
        upload(m_rootBuf, m_rootMatrixData, m_dirtyRoots, 16);
    if (m_fullUploadPending || m_clipsNeedResolveUpload || m_dirtyClips.isValid() || viewDataChanged)
        m_stencilChains.clear();
    if (m_clipsNeedResolveUpload && clipBytes)
        rub->uploadStaticBuffer(m_clipBuf, 0, clipBytes, m_resolvedClips.data());
    else
        upload(m_clipBuf, m_resolvedClips, m_dirtyClips);
    if (m_fullUploadPending || clipBytes)
        m_clipsNeedResolveUpload = false;
    upload(m_arenaVbuf, m_arenaVertexData, m_dirtyArenaVerts);
    upload(m_arenaIbuf, m_arenaIndexData, m_dirtyArenaIndices);
    upload(m_slowVbuf, m_slowVertexData, m_dirtySlowVerts);
    upload(m_slowIbuf, m_slowIndexData, m_dirtySlowIndices);
    m_fullUploadPending = false;
    m_drawListUploadPending = false;

    if (uploadDrawList) {
        if (!m_arenaIndirectData.empty())
            rub->uploadStaticBuffer(m_arenaIndirectBuf, 0, quint32(m_arenaIndirectData.size()), m_arenaIndirectData.data());
        if (m_cullEnabled && m_cullActive) {
            using CullRun = std::array<quint32, 4>;
            static_assert(sizeof(CullRun) == 16);
            QVarLengthArray<CullRun, 64> runTable(qsizetype(m_runs.size()));
            auto *row = runTable.data();
            quint32 chunkCursor = 0;
            for (const Run &run : m_runs) {
                const bool cullable = !run.slow && run.arenaTopology == ArenaTopology::None;
                const quint32 chunks = cullable ? (run.count + 255) / 256 : 0;
                *row++ = { run.base, run.count, chunks, chunkCursor };
                chunkCursor += chunks;
            }
            m_cullChunkCount = chunkCursor;
            m_hasCullableRuns = chunkCursor > 0;
            if (!runTable.isEmpty()) {
                rub->uploadStaticBuffer(m_cullRunBuf, 0, quint32(runTable.size() * sizeof(CullRun)),
                                        runTable.constData());
            }
        }
    }
    m_dirtyPrims.reset();
    m_dirtyStates.reset();
    m_dirtyRoots.reset();
    m_dirtyClips.reset();
    m_dirtyArenaVerts.reset();
    m_dirtyArenaIndices.reset();
    m_dirtySlowVerts.reset();
    m_dirtySlowIndices.reset();

    const bool viewChanged = srbInvalid || viewDataChanged;
    if (viewChanged) {
        if (!m_slowElems.empty() && (!m_viewDataCacheValid
                || memcmp(viewData.projection, m_viewDataCache, sizeof(viewData.projection)) != 0)) {
            markAllSlowElementsDirty();
        }
        if (m_shared->bindlessLayout)
            rub->uploadStaticBuffer(m_viewUbuf, 0, sizeof(viewData), &viewData);
        else
            rub->updateDynamicBuffer(m_viewUbuf, 0, sizeof(viewData), &viewData);
        memcpy(m_viewDataCache, &viewData, sizeof(viewData));
        m_viewDataCacheValid = true;
    }

    if (m_cullEnabled && m_cullActive && (uploadDrawList || viewChanged)) {
        struct {
            float projection[16];
            quint32 runCount;
            quint32 pad[3];
        } cullData;
        memcpy(cullData.projection, projectionMatrix(0).constData(), 16 * sizeof(float));
        cullData.runCount = quint32(m_runs.size());
        cullData.pad[0] = cullData.pad[1] = cullData.pad[2] = 0;
        if (m_shared->cullTable) {
            if (srbInvalid && m_shared->cullTableOwner == this)
                m_shared->cullTableOwner = nullptr;
            rub->uploadStaticBuffer(m_cullUbuf, 0, sizeof(cullData), &cullData);
        } else {
            rub->updateDynamicBuffer(m_cullUbuf, 0, sizeof(cullData), &cullData);
        }
    }

    m_tileSrbDirty |= srbInvalid;

    if (m_cullEnabled && m_cullActive && !m_shared->cullTable && (srbInvalid || !m_cullFlagsSrb)) {
        if (!m_cullFlagsSrb) {
            m_cullFlagsSrb = m_rhi->newShaderResourceBindings();
            m_cullScanSrb = m_rhi->newShaderResourceBindings();
            m_cullScatterSrb = m_rhi->newShaderResourceBindings();
        }
        const auto stage = QRhiShaderResourceBinding::ComputeStage;
        m_cullFlagsSrb->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stage, m_cullUbuf),
            QRhiShaderResourceBinding::bufferLoad(1, stage, m_primBuf),
            QRhiShaderResourceBinding::bufferLoad(2, stage, m_stateBuf),
            QRhiShaderResourceBinding::bufferLoad(3, stage, m_rootBuf),
            QRhiShaderResourceBinding::bufferLoad(4, stage, m_orderBuf),
            QRhiShaderResourceBinding::bufferLoad(6, stage, m_cullRunBuf),
            QRhiShaderResourceBinding::bufferLoadStore(8, stage, m_cullScratchBuf),
            QRhiShaderResourceBinding::bufferLoadStore(cullChunkBufferBinding, stage, m_cullChunkBuf),
        });
        m_cullScanSrb->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stage, m_cullUbuf),
            QRhiShaderResourceBinding::bufferLoad(6, stage, m_cullRunBuf),
            QRhiShaderResourceBinding::bufferStore(7, stage, m_indirectBuf),
            QRhiShaderResourceBinding::bufferLoadStore(cullChunkBufferBinding, stage, m_cullChunkBuf),
        });
        m_cullScatterSrb->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(0, stage, m_cullUbuf),
            QRhiShaderResourceBinding::bufferLoad(4, stage, m_orderBuf),
            QRhiShaderResourceBinding::bufferStore(5, stage, m_culledOrderBuf),
            QRhiShaderResourceBinding::bufferLoad(6, stage, m_cullRunBuf),
            QRhiShaderResourceBinding::bufferLoadStore(8, stage, m_cullScratchBuf),
            QRhiShaderResourceBinding::bufferLoadStore(cullChunkBufferBinding, stage, m_cullChunkBuf),
        });
        if (!m_cullFlagsSrb->create() || !m_cullScanSrb->create()
                || !m_cullScatterSrb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create culling shader resource bindings");
            deleteAndNull(m_cullFlagsSrb, m_cullScanSrb, m_cullScatterSrb);
            m_cullEnabled = false;
            m_textureSetSrbsDirty = true;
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
    if (!set.page) {
        delete set.srb;
    } else if (set.page->table && m_sharedGeneration == m_shared->generation) {
        BindlessPage &page = *set.page;
        GraphicsTable *table = page.table;
        table->sceneSlots.clearBit(page.sceneIndex);
        if (!table->sceneSlots.count(true) && table->srb.get() != m_shared->bindlessLayout) {
            m_shared->graphicsTables.removeOne(table);
            delete table;
        } else {
            updateSceneBuffers(table->srb.get(), page.sceneIndex, nullptr, {});
            if (!page.textureRange.isEmpty()) {
                QList<QRhiTexture *> emptyTextures(page.textureRange.width(), nullptr);
                table->srb->updateResourceArray(7, page.textureRange.x(), emptyTextures.size(),
                                                emptyTextures.constData());
                table->textureSlots.deallocate(page.textureRange);
            }
            if (!table->sceneSlots.count(true))
                table->exclusiveOwner = nullptr;
        }
    }
    if (set.page) {
        set.page->table = nullptr;
        set.page->sceneIndex = -1;
        set.page->textureRange = {};
    }
    set.srb = nullptr;
}

bool Renderer::updateBindlessPage(TextureSet &set, bool buffersChanged)
{
    BindlessPage &page = *set.page;
    if (!buffersChanged && page.table && page.dirtySlots.isEmpty()
            && page.table->uploadedSamplers == m_shared->bindlessSamplers.size())
        return true;

    const Renderer *owner = std::any_of(set.entries.cbegin(), set.entries.cend(), [](const TexRef &entry) {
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
            if (table->sceneSlots.count(true) && table->exclusiveOwner != owner)
                return false;
            if (!table->sceneSlots.count(false))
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
                { m_cullEnabled && m_cullActive ? m_culledOrderBuf : m_orderBuf },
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
    const auto &entries = set.entries;
    const auto upload = [&](int first, int end) {
        textures.clear();
        textures.reserve(end - first);
        for (int i = first; i < end; ++i)
            textures.append(entries[i].texture);
        return set.srb->updateResourceArray(7, page.textureRange.x() + first,
                                            textures.size(), textures.constData());
    };
    if (assigned) {
        if (count && !upload(0, count))
            return false;
    } else {
        auto indices = page.dirtySlots.values();
        std::sort(indices.begin(), indices.end());
        for (qsizetype i = 0; i < indices.size(); ) {
            const int first = indices[i++];
            int end = first + 1;
            while (i < indices.size() && indices[i] == end) {
                ++i;
                ++end;
            }
            if (!upload(first, end))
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

    QVarLengthArray<QRhiShaderResourceBinding::TextureAndSampler, 8> texSamplers;
    for (quint32 i = 0; i < shaderTextureCount; ++i) {
        if (int(i) < set.entries.size() && set.entries[i].texture) {
            texSamplers.append({ set.entries[i].texture, set.entries[i].sampler });
        } else {
            texSamplers.append({ m_shared->dummyTexture, dummySampler });
        }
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
            Binding::sampledTextures(7, fs, shaderTextureCount, texSamplers.constData()),
            Binding::bufferLoad(gradientBufferBinding, fs, m_gradientBuf),
            Binding::sampledTexture(PrimTextureBinding, vs, records.prims.get(), records.sampler.get()),
            Binding::sampledTexture(StateTextureBinding, vs, records.states.get(), records.sampler.get()),
            Binding::sampledTexture(RootTextureBinding, vs, records.roots.get(), records.sampler.get())
        });
    } else {
        setQuadBindings(set.srb, m_vertexClipping, texSamplers.constData(), m_viewUbuf,
                        m_primBuf, m_stateBuf, m_cullEnabled && m_cullActive ? m_culledOrderBuf : m_orderBuf,
                        m_clipBuf, m_rootBuf, m_gradientBuf);
    }
    if (needsCreate) {
        if (!set.srb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create shader resource bindings");
            delete set.srb;
            set.srb = nullptr;
            return false;
        }
    } else {
        set.srb->updateResources(QRhiShaderResourceBindings::BindingsAreSorted);
    }
    return true;
}

bool Renderer::ensurePipelines()
{
    if (m_cullEnabled && m_cullActive && !m_shared->cullFlagsPipeline && m_cullFlagsSrb) {
        if (!m_shared->cullFlagsCs.isValid()) {
            m_shared->cullFlagsCs = QSGMaterialShaderPrivate::loadShader(
                    QLatin1String(":/qt-project.org/scenegraph/shaders_ng/gpu/cullflags.comp.qsb"));
            m_shared->cullScanCs = QSGMaterialShaderPrivate::loadShader(
                    QLatin1String(":/qt-project.org/scenegraph/shaders_ng/gpu/cullscan.comp.qsb"));
            m_shared->cullScatterCs = QSGMaterialShaderPrivate::loadShader(
                    QLatin1String(":/qt-project.org/scenegraph/shaders_ng/gpu/cullscatter.comp.qsb"));
        }
        const auto makeComputePipeline = [this](const QShader &cs,
                                                QRhiShaderResourceBindings *srb) {
            QRhiComputePipeline *p = m_rhi->newComputePipeline();
            p->setShaderStage({ QRhiShaderStage::Compute, cs });
            p->setShaderResourceBindings(srb);
            if (!p->create()) {
                delete p;
                p = nullptr;
            }
            return p;
        };
        if (m_shared->cullFlagsCs.isValid() && m_shared->cullScanCs.isValid() && m_shared->cullScatterCs.isValid()) {
            m_shared->cullFlagsPipeline = makeComputePipeline(m_shared->cullFlagsCs, m_cullFlagsSrb);
            m_shared->cullScanPipeline = makeComputePipeline(m_shared->cullScanCs, m_cullScanSrb);
            m_shared->cullScatterPipeline = makeComputePipeline(m_shared->cullScatterCs, m_cullScatterSrb);
        }
        if (!m_shared->cullFlagsPipeline || !m_shared->cullScanPipeline || !m_shared->cullScatterPipeline) {
            qCWarning(lcGpuRenderer, "Failed to create culling compute pipelines");
            deleteAndNull(m_shared->cullFlagsPipeline, m_shared->cullScanPipeline,
                          m_shared->cullScatterPipeline);
            m_cullEnabled = false;
            m_textureSetSrbsDirty = true;
            for (TextureSet &set : m_textureSets) {
                if (!updateTextureSet(set, true))
                    return false;
            }
            m_textureSetSrbsDirty = false;
        }
    }

    const QSGRenderTarget &rt(renderTarget());
    const int sampleCount = rt.rt->sampleCount();
    if (m_sharedGeneration != m_shared->generation) {
        m_opaquePipeline = nullptr;
        m_alphaPipeline = nullptr;
        memset(m_arenaPipelines, 0, sizeof(m_arenaPipelines));
        m_pipelineRpDesc = nullptr;
        m_sharedGeneration = m_shared->generation;
    }
    const bool sameTarget = m_pipelineRpDesc == rt.rpDesc && m_pipelineSampleCount == sampleCount;
    if (!sameTarget) {
        for (SlowElement &e : m_slowElems) {
            e.pipeline = nullptr;
            e.needsPrepare = true;
        }
        qDeleteAll(m_slowPipelines);
        m_slowPipelines.clear();
        qDeleteAll(m_stencilPipelines);
        m_stencilPipelines.clear();
        m_stencilChains.clear();
        deleteAndNull(m_tilePipeline);
    }
    const bool gles = usesGlesOrderBuffer(m_orderBuf);
    DeferredQuadPipelines *startup = nullptr;
    if (!gles && canDeferQuadPipelines(m_rhi)) {
        if (const auto it = deferredQuadPipelines.find(this); it != deferredQuadPipelines.end())
            startup = &it->second;
    }
    if (!gles && (!startup || !startup->active) && m_opaquePipeline && sameTarget
            && (!m_hasSubpixelRuns || m_subpixelPipelinesResolved)) {
        return true;
    }

    if (startup) {
        const auto targetType = rt.rt->resourceType();
        const bool deferForTarget = targetType == QRhiResource::SwapChainRenderTarget
                || (targetType == QRhiResource::TextureRenderTarget
                    && (m_rhi->backend() == QRhi::Vulkan || m_rhi->backend() == QRhi::OpenGLES2));
        if (startup->eligible && !startup->failed && sampleCount == 1
                && rt.multiViewCount < 2 && deferForTarget) {
            if (sameTarget && startup->active && startup->resolved)
                return true;

            const auto resolveDemand = [&] {
                const quint64 key = (quint64(qHash(rt.rpDesc->serializedFormat())) << 24)
                        | (quint64(sampleCount) << 8);
                const DeferredPipelineBuilder builder{m_rhi, m_shared, rt, m_srb, key, m_vertexClipping,
                    m_curveUnified, m_arenaIcbEnabled, m_rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed)};
                unsigned subpixelFallback = 0;
                m_subpixelPipeline = m_subpixelNoClipPipeline = nullptr;
                if (const unsigned clipped = startup->subpixelRequired & 0x3u) {
                    m_subpixelPipeline = builder.quad(false, false, true);
                    if (!m_subpixelPipeline)
                        subpixelFallback |= clipped;
                }
                if (const unsigned unclipped = startup->subpixelRequired & 0xcu) {
                    m_subpixelNoClipPipeline = builder.quad(false, true, true);
                    if (!m_subpixelNoClipPipeline)
                        subpixelFallback |= unclipped;
                }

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
                startup->active = true;
                startup->resolved = true;
                m_subpixelPipelinesResolved = true;
                m_pipelineRpDesc = rt.rpDesc;
                m_pipelineSampleCount = sampleCount;
                return true;
            }
            startup->failed = true;
            m_pipelineRpDesc = nullptr;
        }
        startup->active = false;
        startup->resolved = false;
        m_opaqueNoClipPipeline = m_alphaNoClipPipeline = nullptr;
    }

    m_opaquePipeline = nullptr;
    m_alphaPipeline = nullptr;
    m_subpixelPipelinesResolved = false;

    if (gles) {
        auto &records = glesRecords.at(this);
        const bool basic = records.sceneIsBasic;
        const bool single = records.usesOnlyFirstSampler;
        const bool scissor = records.usesScissor;
        const bool compact = records.sceneIsCompact;
        if (!sameTarget)
            records.pipelines = {};
        auto &active = records.activePipelines();
        const bool split = compact && records.opaqueIsBasic && ((records.requiredPipelines & 1u) == 0
                || (scissor && records.shaderClipRuns.isEmpty()));
        auto &opaque = split ? records.pipelines.scissor[0] : active[0];
        unsigned missing = compact ? (records.requiredPipelines | records.requiredPipelines >> 2) & 3u
                                   : records.requiredPipelines;
        for (size_t i = 0; i < active.size(); ++i) {
            if (i == 0 ? opaque : active[i])
                missing &= ~(1u << i);
        }
        if (missing) {
            const auto retryStandard = [&] {
                if (!basic && !compact)
                    return false;
                records.basicProgramsFailed |= basic;
                records.compactProgramsFailed |= compact;
                records.sceneIsBasic = records.sceneIsCompact = false;
                records.usesOnlyFirstSampler = records.usesScissor = false;
                return ensurePipelines();
            };
            const QShader vertex = loadGlesShader(compact ? GlesShader::CompactVertex
                    : basic ? GlesShader::BasicVertex : GlesShader::Vertex);
            if (!vertex.isValid())
                return retryStandard();
            const bool redSdf = m_rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed);
            const QShader compactFragment = compact
                    ? loadGlesShader(redSdf ? GlesShader::Compact : GlesShader::CompactAlpha) : QShader();
            const auto fragmentShader = [basic, single, redSdf](bool clips) {
                if (basic) {
                    if (single)
                        return loadGlesShader(clips ? GlesShader::SingleClip : GlesShader::SingleNoClip);
                    return loadGlesShader(clips ? GlesShader::Clip : GlesShader::NoClip);
                }
                if (clips)
                    return QSGMaterialShaderPrivate::loadShader(redSdf
                        ? QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad.frag.qsb")
                        : QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad_a.frag.qsb"));
                return QSGMaterialShaderPrivate::loadShader(redSdf
                    ? QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad_noclip.frag.qsb")
                    : QLatin1StringView(":/qt-project.org/scenegraph/shaders_ng/gpu/uberquad_noclip_a.frag.qsb"));
            };
#if defined(Q_OS_ANDROID) && QT_CONFIG(opengl)
            if (compact && startupProgram.exists())
                (*startupProgram)->seed(m_rhi, nullptr);
#endif
            const auto layout = glesQuadLayout();
            for (size_t i = 0; i < active.size(); ++i) {
                if (!(missing & (1u << i)))
                    continue;
                const bool simple = split && i == 0;
                const QShader vs = simple ? loadGlesShader(GlesShader::BasicVertex) : vertex;
                const QShader fragment = simple ? loadGlesShader(GlesShader::NoClip)
                        : compact ? compactFragment : fragmentShader(i < 2 && !scissor);
                const auto fallback = [&] {
                    if (!simple)
                        return retryStandard();
                    records.basicProgramsFailed = true;
                    records.opaqueIsBasic = false;
                    return ensurePipelines();
                };
                if (!vs.isValid() || !fragment.isValid())
                    return fallback();
                const bool alpha = i % 2;
                auto pipeline = std::unique_ptr<QRhiGraphicsPipeline>(m_rhi->newGraphicsPipeline());
                pipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
                pipeline->setSampleCount(sampleCount);
                pipeline->setDepthTest(true);
                pipeline->setDepthWrite(!alpha);
                pipeline->setDepthOp(QRhiGraphicsPipeline::LessOrEqual);
                if ((scissor || compact) && i < 2)
                    pipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
                if (alpha) {
                    QRhiGraphicsPipeline::TargetBlend blend;
                    blend.enable = true;
                    pipeline->setTargetBlends({blend});
                }
                pipeline->setVertexInputLayout(layout);
                setPipelineShaders(pipeline.get(), vs, fragment);
                pipeline->setShaderResourceBindings(m_srb);
                pipeline->setRenderPassDescriptor(rt.rpDesc);
                if (!pipeline->create())
                    return fallback();
                (i == 0 ? opaque : active[i]) = std::move(pipeline);
                qCDebug(lcGpuRenderer, "created GLES pipeline slot %zu (compact=%d basic=%d scissor=%d)",
                        i, compact, basic, scissor);
            }
        }
        m_opaquePipeline = opaque.get();
        m_alphaPipeline = active[1].get();
        m_opaqueNoClipPipeline = compact ? m_opaquePipeline : active[2].get();
        m_alphaNoClipPipeline = active[compact ? 1 : 3].get();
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
        if (records.storageStale && !records.sceneIsBasic && !records.sceneIsCompact) {
            if (std::exchange(records.clipIndicesMasked, false))
                uploadRecordChanges(rub, records.states.get(), nullptr, std::as_bytes(std::span(m_states)),
                                    sizeof(NodeStateRecord), m_dirtyStates, true);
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
    if (!m_arenaIcbEnabled || !m_sceneReady || m_tiledThisFrame || m_arenaSpans.empty())
        return;

    if (!m_arenaIcbsStale && m_arenaSpanIcbs.size() >= m_arenaSpans.size())
        return;
    m_arenaIcbsStale = false;
    if (m_arenaSpanIcbs.size() < m_arenaSpans.size())
        m_arenaSpanIcbs.resize(m_arenaSpans.size(), nullptr);

    if (*rub) {
        cb->resourceUpdate(*rub);
        *rub = nullptr;
    }

    for (size_t i = 0; i < m_arenaSpans.size(); ++i) {
        const ArenaSpan &span = m_arenaSpans[i];
        const QRhiIndirectCommandBuffer::Type type = span.indexed
                ? QRhiIndirectCommandBuffer::IndexedDraws
                : QRhiIndirectCommandBuffer::Draws;
        QRhiIndirectCommandBuffer *&icb = m_arenaSpanIcbs[i];
        if (icb && (icb->type() != type || icb->maxCommandCount() < span.count)) {
            delete icb;
            icb = nullptr;
        }
        if (!icb) {
            icb = m_rhi->newIndirectCommandBuffer(type, qMax(span.count, 16u));
            if (!icb->create()) {
                qCWarning(lcGpuRenderer,
                          "Failed to create an arena indirect command buffer; "
                          "using plain indirect multi-draws");
                delete icb;
                icb = nullptr;
                for (QRhiIndirectCommandBuffer *o : m_arenaSpanIcbs)
                    delete o;
                m_arenaSpanIcbs.clear();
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
    if ((rt.rt->resourceType() != QRhiResource::SwapChainRenderTarget
                 && !m_tiledAllowTextureTargets)
            || rt.rt->sampleCount() != 1) {
        return false;
    }

    for (quint32 p : m_paintOrder) {
        const quint32 kind = m_prims[p].kindTex & 0xffu;
        if (kind != quint32(MaterialKind::FlatColor)
                && kind != quint32(MaterialKind::RoundedRect)) {
            return false;
        }
        if (m_arenaRefs[p].topology != ArenaTopology::None
                || m_primSlow[p] != SlowNone
                || m_states[m_prims[p].stateIndex].clipIndex != ClipNone) {
            return false;
        }
    }

    const QMatrix4x4 invProj = projectionMatrixWithNativeNDC(0).inverted();
    const QVector4D sceneA = invProj * QVector4D(-1, -1, 0, 1);
    const QVector4D sceneB = invProj * QVector4D(1, 1, 0, 1);
    const float minX = qMin(sceneA.x(), sceneB.x());
    const float maxX = qMax(sceneA.x(), sceneB.x());
    const float minY = qMin(sceneA.y(), sceneB.y());
    const float maxY = qMax(sceneA.y(), sceneB.y());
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
    if (size_t(tilesX) > maxTiles / size_t(tilesY)
            || m_states.size() > std::numeric_limits<quint32>::max() / 48)
        return false;
    const size_t tileCount = size_t(tilesX) * size_t(tilesY);
    size_t entryCount = 0;

    struct Binned { int x0, y0, x1, y1; quint32 prim; };
    std::vector<Binned> binned;
    binned.reserve(m_paintOrder.size());
    std::vector<quint32> counts(tileCount, 0);
    for (quint32 p : m_paintOrder) {
        const PrimRecord &pr = m_prims[p];
        if (pr.rect[2] <= 0.0f || pr.rect[3] <= 0.0f)
            continue;
        const NodeStateRecord &st = m_states[pr.stateIndex];
        if (st.rootIndex >= m_roots.size())
            continue;
        QMatrix4x4 local(Qt::Uninitialized);
        memcpy(local.data(), st.xform, 16 * sizeof(float));
        local.optimize();
        const QMatrix4x4 m = m_roots[st.rootIndex].abs * local;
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
        Binned b;
        b.x0 = tile(sceneR.left() - minX, tilesX);
        b.x1 = tile(sceneR.right() - minX, tilesX);
        b.y0 = tile(sceneR.top() - minY, tilesY);
        b.y1 = tile(sceneR.bottom() - minY, tilesY);
        if (b.x1 < b.x0 || b.y1 < b.y0)
            return false;
        entryCount += size_t(b.x1 - b.x0 + 1) * size_t(b.y1 - b.y0 + 1);
        if (entryCount > maxEntries)
            return false;
        b.prim = p;
        binned.push_back(b);
        for (int y = b.y0; y <= b.y1; ++y)
            for (int x = b.x0; x <= b.x1; ++x)
                counts[size_t(y) * tilesX + x]++;
    }

    m_tileHeaderData.resize(tileCount * 8);
    quint32 *hdr = reinterpret_cast<quint32 *>(m_tileHeaderData.data());
    quint32 total = 0;
    for (size_t t = 0; t < tileCount; ++t) {
        hdr[t * 2] = counts[t];
        hdr[t * 2 + 1] = total;
        total += counts[t];
    }
    Q_ASSERT(total == entryCount);
    m_tileEntryData.resize(qMax<size_t>(entryCount, 1) * sizeof(quint32));
    quint32 *ent = reinterpret_cast<quint32 *>(m_tileEntryData.data());
    std::fill(counts.begin(), counts.end(), 0);
    for (const Binned &b : binned) {
        for (int y = b.y0; y <= b.y1; ++y) {
            for (int x = b.x0; x <= b.x1; ++x) {
                const size_t t = size_t(y) * tilesX + x;
                ent[hdr[t * 2 + 1] + counts[t]++] = b.prim;
            }
        }
    }

    m_tileInvData.resize(qMax<size_t>(m_states.size(), 1) * 48);
    float *invOut = reinterpret_cast<float *>(m_tileInvData.data());
    for (size_t s = 0; s < m_states.size(); ++s) {
        QMatrix4x4 local(Qt::Uninitialized);
        memcpy(local.data(), m_states[s].xform, 16 * sizeof(float));
        local.optimize();
        const QMatrix4x4 inv = (m_states[s].rootIndex < m_roots.size()
                ? m_roots[m_states[s].rootIndex].abs * local : local).inverted();
        float *o = invOut + s * 12;
        for (int k = 0; k < 4; ++k) {
            o[k] = inv(0, k);
            o[4 + k] = inv(1, k);
            o[8 + k] = inv(3, k);
        }
    }

    const auto ensureTileStorage = [&](QRhiBuffer *&buf, size_t size) {
        return ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static,
                                    QRhiBuffer::StorageBuffer, quint32(size), m_tileSrbDirty);
    };
    if (!ensureTileStorage(m_tileHeaderBuf, m_tileHeaderData.size())
            || !ensureTileStorage(m_tileEntryBuf, m_tileEntryData.size())
            || !ensureTileStorage(m_tileInvBuf, m_tileInvData.size())
            || !ensureBufferCapacity(m_rhi, m_tileUbuf, QRhiBuffer::Dynamic,
                                     QRhiBuffer::UniformBuffer, 144, m_tileSrbDirty)) {
        return false;
    }

    rub->uploadStaticBuffer(m_tileHeaderBuf, 0, quint32(m_tileHeaderData.size()),
                            m_tileHeaderData.data());
    rub->uploadStaticBuffer(m_tileEntryBuf, 0, quint32(m_tileEntryData.size()),
                            m_tileEntryData.data());
    rub->uploadStaticBuffer(m_tileInvBuf, 0, quint32(m_tileInvData.size()),
                            m_tileInvData.data());
    struct {
        float projection[16];
        float corners[12];
        float grid[4];
        float counts[4];
    } tu;
    memcpy(tu.projection, projectionMatrix(0).constData(), 16 * sizeof(float));
    const float triX[3] = { minX, minX + 2.0f * sceneW, minX };
    const float triY[3] = { minY, minY, minY + 2.0f * sceneH };
    for (int i = 0; i < 3; ++i) {
        tu.corners[i * 4 + 0] = triX[i];
        tu.corners[i * 4 + 1] = triY[i];
        tu.corners[i * 4 + 2] = 0.0f;
        tu.corners[i * 4 + 3] = 0.0f;
    }
    tu.grid[0] = minX;
    tu.grid[1] = minY;
    tu.grid[2] = 1.0f / tileScene;
    tu.grid[3] = float(tilesX);
    tu.counts[0] = float(tilesY);
    tu.counts[1] = tu.counts[2] = tu.counts[3] = 0.0f;
    rub->updateDynamicBuffer(m_tileUbuf, 0, sizeof(tu), &tu);

    if (!m_tileSrb || m_tileSrbDirty) {
        if (!m_tileSrb)
            m_tileSrb = m_rhi->newShaderResourceBindings();
        const auto fs = QRhiShaderResourceBinding::FragmentStage;
        m_tileSrb->setBindings({
            QRhiShaderResourceBinding::uniformBuffer(
                    0, QRhiShaderResourceBinding::VertexStage | fs, m_tileUbuf),
            QRhiShaderResourceBinding::bufferLoad(2, fs, m_primBuf),
            QRhiShaderResourceBinding::bufferLoad(3, fs, m_stateBuf),
            QRhiShaderResourceBinding::bufferLoad(gradientBufferBinding, fs, m_gradientBuf),
            QRhiShaderResourceBinding::bufferLoad(10, fs, m_tileInvBuf),
            QRhiShaderResourceBinding::bufferLoad(11, fs, m_tileHeaderBuf),
            QRhiShaderResourceBinding::bufferLoad(tileEntryBufferBinding, fs, m_tileEntryBuf),
        });
        if (!m_tileSrb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create tile eval SRB");
            delete m_tileSrb;
            m_tileSrb = nullptr;
            return false;
        }
        m_tileSrbDirty = false;
    }

    if (!m_tilePipeline) {
        if (!m_tileVs.isValid()) {
            m_tileVs = QSGMaterialShaderPrivate::loadShader(
                    QLatin1String(":/qt-project.org/scenegraph/shaders_ng/gpu/tileeval.vert.qsb"));
            m_tileFs = QSGMaterialShaderPrivate::loadShader(
                    QLatin1String(":/qt-project.org/scenegraph/shaders_ng/gpu/tileeval.frag.qsb"));
        }
        if (!m_tileVs.isValid() || !m_tileFs.isValid())
            return false;
        QRhiGraphicsPipeline *ps = m_rhi->newGraphicsPipeline();
        setPipelineShaders(ps, m_tileVs, m_tileFs);
        ps->setVertexInputLayout(QRhiVertexInputLayout());
        ps->setTopology(QRhiGraphicsPipeline::Triangles);
        setPipelineTarget(ps, m_tileSrb, rt);
        ps->setDepthTest(false);
        ps->setDepthWrite(false);
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = true;
        blend.srcColor = QRhiGraphicsPipeline::One;
        blend.dstColor = QRhiGraphicsPipeline::OneMinusSrcAlpha;
        blend.srcAlpha = QRhiGraphicsPipeline::One;
        blend.dstAlpha = QRhiGraphicsPipeline::OneMinusSrcAlpha;
        ps->setTargetBlends({ blend });
        if (!ps->create()) {
            qCWarning(lcGpuRenderer, "Failed to create tile eval pipeline");
            delete ps;
            return false;
        }
        m_tilePipeline = ps;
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
            QRhiBuffer *inputs[] = { m_cullUbuf, m_primBuf, m_stateBuf, m_rootBuf, m_orderBuf };
            bool ok = true;
            for (size_t i = 0; i < std::size(inputs); ++i) {
                const Binding::BufferBinding buffer { inputs[i] };
                ok &= table->updateResourceArray(int(i), 0, 1, &buffer);
            }
            const Binding::BufferBinding outputs[] = {
                { m_cullScratchBuf }, { m_cullChunkBuf }, { m_culledOrderBuf }, { m_indirectBuf }
            };
            const Binding::BufferBinding runs { m_cullRunBuf };
            ok &= table->updateResourceArray(5, 0, std::size(outputs), outputs);
            ok &= table->updateResourceArray(6, 0, 1, &runs);
            if (!ok) {
                m_shared->cullTableOwner = nullptr;
                m_cullEnabled = m_cullThisFrame = false;
                for (TextureSet &set : m_textureSets)
                    m_sceneReady &= updateTextureSet(set, true);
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
        cb->beginComputePass(rub);
        cb->setComputePipeline(m_shared->cullFlagsPipeline);
        cb->setShaderResources(m_cullFlagsSrb);
        cb->dispatch(int(m_cullChunkCount), 1, 1);
        cb->setComputePipeline(m_shared->cullScanPipeline);
        cb->setShaderResources(m_cullScanSrb);
        cb->dispatch(1, 1, 1);
        cb->setComputePipeline(m_shared->cullScatterPipeline);
        cb->setShaderResources(m_cullScatterSrb);
        cb->dispatch(int(m_cullChunkCount), 1, 1);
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
        for (const TexRef &e : set.entries) {
            if (e.texture == texture)
                return true;
        }
    }
    for (const SlowElement &e : m_slowElems) {
        if (!e.srb)
            continue;
        for (auto it = e.srb->cbeginBindings(); it != e.srb->cendBindings(); ++it) {
            const QRhiShaderResourceBinding::Data *d =
                    QRhiImplementation::shaderResourceBindingData(*it);
            if (d->type() == QRhiShaderResourceBinding::SampledTexture
                    || d->type() == QRhiShaderResourceBinding::Texture) {
                for (int i = 0; i < d->stex().count(); ++i) {
                    if (d->stex().texSamplers[i].tex == texture)
                        return true;
                }
            }
        }
    }
    return false;
}

void Renderer::render()
{
    if (!renderTarget().rt)
        return;

    const QSGRenderTarget &rt(renderTarget());

    if (m_shared->layerAtlas)
        m_shared->layerAtlas->flush(rt.cb);

    QElapsedTimer timer;
    const bool logFrames = lcGpuRenderer().isDebugEnabled();
    if (logFrames)
        timer.start();
    const bool wasFullRebuild = m_needsFullRebuild;

    QRhiResourceUpdateBatch *rub = m_rhi->nextResourceUpdateBatch();
    prepareFrame(rub);
    const qint64 prepareUs = logFrames ? timer.nsecsElapsed() / 1000 : 0;

    const qint64 t0 = logFrames ? timer.nsecsElapsed() : 0;
    rub = recordCullPass(rt.cb, rub);
    buildArenaSpanIcbs(rt.cb, &rub);

    rt.cb->beginPass(rt.rt, clearColor(), QRhiDepthStencilClearValue(1.0f, 0), rub,
                     QRhiCommandBuffer::ExternalContent);
    const qint64 t1 = logFrames ? timer.nsecsElapsed() : 0;

    if (m_renderPassRecordingCallbacks.start)
        m_renderPassRecordingCallbacks.start(m_renderPassRecordingCallbacks.userData);

    DrawBindings bound;
    if (m_sceneReady) {
        const QRect vr = viewportRect();
        const QRhiViewport viewport(vr.x(), deviceRect().bottom() - vr.bottom(),
                                    vr.width(), vr.height());
        recordDraws(rt.cb, viewport, bound);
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
                qint64(m_shared->graphicsTables.size()), bound.count, m_clips.size(), m_roots.size(), wasFullRebuild, prepareUs, (t1 - t0) / 1000,
                (t2 - t1) / 1000, m_cullThisFrame ? 1 : 0, m_tiledThisFrame ? 1 : 0,
                rt.cb->lastCompletedGpuTime() * 1e6);
    }
}

void Renderer::recordDraws(QRhiCommandBuffer *cb, const QRhiViewport &viewport, DrawBindings &bound)
{
    const bool gles = usesGlesOrderBuffer(m_orderBuf);
    const auto *records = gles ? &glesRecords.at(this) : nullptr;
    if (m_tiledThisFrame) {
        cb->setGraphicsPipeline(m_tilePipeline);
        cb->setViewport(viewport);
        cb->setShaderResources(m_tileSrb);
        bound.pipeline = nullptr;
        cb->draw(3);
        return;
    }

    bool viewportSet = false;
    quint32 activeStencil = ClipNone;
    const QRhiBuffer *boundArenaInstanceBuf = nullptr;
    int boundArenaIndexFormat = -1;
    for (size_t i = 0; i < m_runs.size(); ++i) {
        const Run &run = m_runs[i];
        if (run.slow) {
            bound.pipeline = nullptr;
            for (quint32 j = 0; j < run.count; ++j) {
                const quint32 primIndex = m_order[run.base + j];
                const SlowElement &e = m_slowElems[m_primSlow[primIndex]];
                if (e.stencil) {
                    const quint32 clip = m_states[e.stateIndex].clipIndex;
                    if (clip != activeStencil) {
                        auto it = m_stencilChains.find(clip);
                        if (it == m_stencilChains.end())
                            continue;
                        stampStencilChain(*it, viewport);
                        activeStencil = clip;
                    }
                }
                if (e.renderNode) {
                    drawRenderNode(e, viewport);
                    activeStencil = ClipNone;
                } else {
                    drawSlowElement(e, viewport);
                }
            }
            viewportSet = false;
            boundArenaInstanceBuf = nullptr;
        } else if (run.arenaTopology == ArenaTopology::None) {
            QRhiGraphicsPipeline *pipeline = run.opaque
                    ? (run.hasClips ? m_opaquePipeline : m_opaqueNoClipPipeline)
                    : (run.hasClips ? m_alphaPipeline : m_alphaNoClipPipeline);
            if (run.hasSubpixelText) {
                if (QRhiGraphicsPipeline *subpixel = run.hasClips ? m_subpixelPipeline
                                                                  : m_subpixelNoClipPipeline) {
                    pipeline = subpixel;
                }
            }
            cb->setGraphicsPipeline(pipeline);
            if (!viewportSet) {
                cb->setViewport(viewport);
                viewportSet = true;
            }
            if (records && (records->sceneIsCompact || (records->usesScissor && run.hasClips))) {
                const bool scissor = records->usesScissor && run.hasClips
                        && (records->shaderClipRuns.isEmpty() || !records->shaderClipRuns.testBit(qsizetype(i)));
                const auto clip = scissorForClip(scissor ? m_states[m_prims[m_order[run.base]].stateIndex].clipIndex
                                                        : ClipNone);
                const auto rect = clip.scissor();
                if (rect[2] <= 0 || rect[3] <= 0)
                    continue;
                cb->setScissor(clip);
            }
            bindTextureSet(cb, run, pipeline, bound);
            if (m_cullThisFrame) {
                cb->drawIndirect(m_indirectBuf,
                                 quint32(i) * sizeof(QRhiIndirectDrawCommand), 1);
            } else {
                if (gles) {
                    const QRhiCommandBuffer::VertexInput input(m_orderBuf, run.base * sizeof(quint32));
                    cb->setVertexInput(0, 1, &input);
                }
                cb->draw(4, run.count);
            }
        } else {
            const int famIdx = int(run.arenaFamily);
            const int topoIdx = run.arenaTopology == ArenaTopology::TriangleStrip ? 0 : 1;
            auto *pipeline = m_arenaPipelines[famIdx][topoIdx][run.opaque ? 1 : 0][run.hasClips ? 0 : 1];
            cb->setGraphicsPipeline(pipeline);
            if (!viewportSet) {
                cb->setViewport(viewport);
                viewportSet = true;
            }
            bindTextureSet(cb, run, pipeline, bound);
            const QRhiCommandBuffer::IndexFormat indexFormat = arenaIndexFormatFor(run.arenaFamily);
            if (boundArenaInstanceBuf != m_arenaInstanceBuf
                    || boundArenaIndexFormat != int(indexFormat)) {
                const QRhiCommandBuffer::VertexInput vin[] = {
                    { m_arenaVbuf, 0 }, { m_arenaInstanceBuf, 0 }
                };
                cb->setVertexInput(0, 2, vin, m_arenaIbuf, 0, indexFormat);
                boundArenaInstanceBuf = m_arenaInstanceBuf;
                boundArenaIndexFormat = int(indexFormat);
            }
            if (run.arenaSpanCount > 0) {
                for (quint32 s = 0; s < run.arenaSpanCount; ++s) {
                    const quint32 spanIndex = run.firstArenaSpan + s;
                    const ArenaSpan &span = m_arenaSpans[spanIndex];
                    QRhiIndirectCommandBuffer *icb =
                            spanIndex < m_arenaSpanIcbs.size() ? m_arenaSpanIcbs[spanIndex]
                                                               : nullptr;
                    if (icb) {
                        cb->executeIndirect(icb);
                    } else if (span.indexed) {
                        cb->drawIndexedIndirect(m_arenaIndirectBuf, span.byteOffset,
                                                span.count,
                                                sizeof(QRhiIndexedIndirectDrawCommand));
                    } else {
                        cb->drawIndirect(m_arenaIndirectBuf, span.byteOffset,
                                         span.count, sizeof(QRhiIndirectDrawCommand));
                    }
                }
            } else {
                for (quint32 j = 0; j < run.count; ++j) {
                    const quint32 primIndex = m_order[run.base + j];
                    const ArenaRef &ref = m_arenaRefs[primIndex];
                    if (ref.indexCount > 0) {
                        cb->drawIndexed(ref.indexCount, 1, ref.firstIndex,
                                        qint32(ref.firstVertex), primIndex);
                    } else {
                        cb->draw(ref.vertexCount, 1, ref.firstVertex, primIndex);
                    }
                }
            }
        }
    }
}

}

QT_END_NAMESPACE
