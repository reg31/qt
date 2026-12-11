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

#include <QtCore/qbitarray.h>
#include <QtCore/qbytearray.h>
#include <QtCore/qelapsedtimer.h>
#include <QtCore/qmath.h>
#include <QtCore/qmutex.h>
#include <QtCore/qscopeguard.h>

#include <QtGui/private/qrhi_p.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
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

// A transform node is promoted to a root when at least this many renderable
// (geometry or render) nodes move with it; a moving promoted subtree costs
// one 64-byte patch.
static constexpr int rootPromotionThreshold = 16;

// Must match textures[] in uberquad.frag, even when strict texturing limits
// each set to one active texture. Unused shader slots bind the dummy texture.
static constexpr quint32 shaderTextureCount = 8;
static const quint32 texSlotsPerSet = qEnvironmentVariableIsSet("QSG_GPU_STRICT_TEXTURING")
        ? 1 : shaderTextureCount;

// kindTex bits 13..22 address a texture, bits 23 and up address a sampler.
static constexpr int texturesPerPage = 1024;
// Two filters and three wrap modes in each direction (see samplerFor()).
static constexpr int samplerCapacity = 18;
static constexpr int sceneStorageBufferCount = 6;
static constexpr int quadVertexStorageBlocks = 4;   // prim, state, order, root
static constexpr int quadFragmentStorageBlocks = 4; // prim, state, clip, gradient
static constexpr int quadCombinedStorageBlocks = quadVertexStorageBlocks + quadFragmentStorageBlocks;
using Binding = QRhiShaderResourceBinding;

namespace {
// Highest fixed storage buffer binding in each of the three shader layouts.
constexpr int gradientBufferBinding = 8;
constexpr int cullChunkBufferBinding = 9;
constexpr int tileEntryBufferBinding = 12;
constexpr int RecordsPerRow = 256;
constexpr int PrimTextureBinding = 10;
constexpr int StateTextureBinding = 11;
constexpr int RootTextureBinding = 12;

enum class GlesShader {
    Vertex, BasicVertex, Clip, NoClip, SingleClip, SingleNoClip, Compact, CompactAlpha, CompactVertex
};

#if defined(Q_OS_ANDROID)
// Packed GLSL ES 3.1 programs and reflection; the GL driver still links them at runtime.
constexpr char glesVertexPack[] =
    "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";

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
    "AAAxt3icrRprb+PGkZc0zcEfgqBt8plBgYC0ZZVPUYovbvNAcgEC1GjaT4Fh8ETKIixTMh825cY/tL+mnZl9cJekJPtQHuQj"
    "d2dm572zQxqGcWQYxu/g95p+98aVUcNfw/gAfh/+l1/GwPUJARdGbCRGBv8Ymd/vQ/mcUEpAWBgXgIjIt/DMVvvoMGpqNEZF"
    "aN/CihWhfga/jw8zOjfWxgp+BWfU2IfyJ0K5gTVyYPYCkDJg1DD+iMiH2ZzDSpmxMX4idGTaMP6AUh5eswTkFNBSWHVN8n0I"
    "v1f7EF8R9QWp5dr47iVyiusDYv1HaU3koAId10AWZ653zOD1usPKa4CLASY2mG3Uud71KZ/4BPhmOhOkP5FaVBf7aM9i3+xb"
    "jLl3AfzPAZyrhjPQu16T4e8NhwN+egjQ5YDmIUCfAzq7AD8HgWPiE/XcdaC/KZx36AtnZYDf7wbckCUdDvj2EKDLAX/eBXhh"
    "MHW/IpEqHqM1yYD+a3Hn+7iDx8z3Hhdf7NXEkHYe/efP92lRZuvc9F3HTMujTZHOMxpYZtfLjblYrePqrDec5TB4VFZFPa/M"
    "71bZ5ujfRyZc9+k8MAEWZuVjlt87+qOrP/rssQai5iYu0rz6KU/SRhm9yfJEA0oc/REoPgFDq3i7rivrHYBn+bX5tTkdmWWV"
    "BL5jA1dxss5XW/NdvVikhfljEScZrPVtveDM18RQElfxr5dAz7xuIYZoh7tpo0ZauvikkJ2zySGSkW3WebZYF7dcz2V8u1ml"
    "hfe9WaVNVRdp+ev0ssVcredxhVb52vRtUCWq1DPvr+r7swGQiQ3mjCsOFwAcCpgNgYYaKJIsk8VFXMS35RB41ILXnDSwW8Tf"
    "ZtUgvGMrTMzXq3UxBBXoVJELdISLIrsdAvcUcHQLoAya5q7UB3cFDz5KN0/z9GK9i1kYYdwuivj6O8bvEQ0wA/2yWlcWLVrC"
    "3YjprL63uQOUD1k1X5oWTto0wsbxmsdlajr1V3KgncKrSMHqubC+Jb3AuRzhAmcS+Emn6L6YorubYpIu4npVvZSiN0zx6ejp"
    "6IjyCsTPegNaz1DTTH/vwGNGLOuYy3i1+CV7TNXni0Y8berV6ue1+vQ2EwpnYxUYD4miF/5z/QOOWUifc8QRAcg6FUvZ5olp"
    "Wd7YMY/NduzYrDScKz+asudsYVqVeW4647BrWAQC2qfzFbiItTFPOY8jAHZGXBhOlikmXZXpMBFOgyRGQrtpcFtsQA7G5RN3"
    "VJHMyHuZrot0wV11sy753TIVQ41Q5rv1egVjRZXN4xVqC/DML8HDbPMLiI5a00zg+K1mBFJPNQAFhGDV8faQAlrQRgVlyzUw"
    "1S4pWHCD57DgBoC8TJ/BgYAcYGDJOBArCg688DkceCFK1jyDAwE5xAH5AKapcQiO2q6tRgnz8Qa9+zbLLZRlRLLbXdi3Gcra"
    "gJMNApLfzNd1XglHOD8nT/jS9MKwVoDWi0WZIhQHmolJljZhQtlex7Q7MpRLpTigrQFA8cGq8008v3kL8nqNO7HAIWzIL93B"
    "ra2yusEtCwiU40dNUhy+cknU/riH46TW/hw5I+m0PxfwubeZOneNxtESHUGPBBPixhM3vrgJ7NaLGvMcNNZ0nQhKBZMFM9rN"
    "rc/g/zfMQHB7cmLvSNnMCvluK4CnZJdnGg5DgeS+wyD5kEHy1iBybWmYK3TrXJhGyqSodKKYaGg+6phqCGbaMdkQzKxjOh0m"
    "HzbhVSgsNRE3kbiZiptZR3pmzDdA09bGdfvgxVP5bdZYFAcjUv6I6Z7tCBYGKniF+RfzNm6snD2OzNl4xq4oiEIv8CInmkZT"
    "P3Q91w2DaBqmp05k813EHTt210ZP2pMIQ1xfhyPnzhXliy1eEYDXd2wj8iGVr7bX6/yXZGHRRnMnNxyxlxfi5qqs0o14KNPr"
    "W/BTtlEFJliD35VZktrt+cMzE/RQmB8/PoA+8KbZninTmHwQic3TnQbwwD3cs+7GDagWE+/IhIctgBc2G9naQ7QfyhZ1ywEJ"
    "tVFQG7u7LJPwBssFsMZZu+1euQG6eEElhj4xcdvsgGC9/QUgMEknFSx+DEIhy2/oecueD1cfjARSVyE5A1GoMjBx+wxEITFQ"
    "MgZKwUDJGCifwwCRaIV9alWdwykpXqn6S7KyUlmKejXZjaylAAPKIMh3OVpqZN6NKYrI40RgCI8Da2GMtE7OlrvNEhTvBlIl"
    "ln+4+SJ2C8Y4FA4xX5cWoADxEnZWvFMoIusAmMAxAuKBIaKXWAWQRUy+uxN7h7Qm18XUQWvLOGexZrn47NDzO+no56CE7QBT"
    "mFnuMALumNMXA/UmRraF8CMCRznid6XFBRlhNdlmJUhKUJpGoTvxwzB0g9Cb+JPInU4hK00A7sY+a48I8+W6SP6BJntRtriR"
    "B4M0HzGPhUNcWmiJYl46qnVupIaZjW66GudIropE9kfVdpD74yqRe1wYlz8W6mTDLg27nWFZ420wkMAVlDmQzyFT5xajB8YO"
    "Zg5dsxD0GvjuJHAmHvoPANudY4Mg4koi7nsSyYgRkOyUHE+c1pBB4WbMBDoSadPtI7m7kWCEL3VCWGwJgbsHi68lsdzDWMlP"
    "WCUhm6cooTrz9xrDg8ieEk/dZESoFNMMWUQ2HCpZXAJxTD6n+H8jN+GWAFsBKZDIp+ZdnwTAMBp40xIRmy9lO0GLlQmctROx"
    "xHvUC+25Ept97EzJlIKBye+2WrDBEQ61T70pPgjY2ICiYd6KauW/CqfKDkcHQNg9MGl1a2ABHrWpS6BsVRQdjfYXQMLtFdce"
    "96oYLb0eQH4cQkYRcPuSrO1M2VyGieO8XAZAkmxsXyqDivywTwbJmnr4LJh0rua3dOrD7G8lWOxAxgBXYFsHjWz5SKPF2aYR"
    "WRUJMEddpfl1teR+zkopRsp+vsvuptaMBBvPpabyu0zJbZW2qJwC2S/I2VEJYEEtrGVRISqReZqtaJuHvO754WwazRx3Mo0m"
    "nudEju96IfDnU+BNZRWi7Hh47huHwPAM0rPrzSYgBEcEwcVy2mk1zQc6Y0rLVhZmok1EorbTD0ohuozLC6KHVJUqVS71zTfU"
    "nNi3nai6Y8RwJyJDEQFWN/PaBWstW0khV5Op0oxDZqkr1c0SWjsAoFpfZ+4nOwKbdTk4R12BdHCKmgJK+kCWlKM1S4+HTv1Y"
    "KMhmeBtoQ1UxIz8AzHrU2WpFESv0wkwRkxnUDQyW3Yigc7quFXl6Vy3yVdSrKAhUG0STSHucasBTX6c1DUXGwPYFGiZNrjGe"
    "nDN298b02J3oYLTCt6UcwDM0xNOyJq/0xFAn5YFk6AIvzJTkXMzBDx3cUVe8bi6wW4sVKKA5IsVEk2DqhVPPmXkeqCKEONh7"
    "/Na42ruktO8wIS56a0sdhOd0cNq6JDDhAkL+A3oNgk6IPG8LEnigKhHyg28hWP2PRy6eYE8JF5uahMcYt7UIpT6B6FedQuqA"
    "Qon+ij9dcDyWs+6BLjpLc7tkH1BOH4gJO4kEO1RMnWLCw41tgCFd/J4aD6+gCwyrscX2LsH01Qb0e4g4dQZEbP6fIrYrDIvY"
    "7F2C27jNUjqIktjRMe8GU37YSfndpiVzxuF5tE+nVdDtV+rbNl87UJqVmoMqc67Dm1varG9CnUJ7m+y9cQHF9vOsVqbcvdRm"
    "CDrGF/vDg59FaGM65mUPNjSgIAS+qMeG/2/1E0bfMgdzUMxLB1Z2cKpdn3sBPdy5dBd4XkpjaG2eWqYyS2GZdGL2clXH/ajr"
    "gW4it07BL4r0iC8D9hwJ1IqGOgpI7WwniNfxZby09yT+gEP3gIK+V/dgMGpIgD0wE1ZL6hC063OAiB260+Kso/RQykr9IqEA"
    "6bWy1nLlKxZXBoArI8CVIeBGgxbaa3nGBOvOM+cy/0rv5r4yY7vv8VjaUiycwPQB98d67VcseS7JM8JuTzQANRUJFUbsLcy/"
    "sFcQNFOttt9iodkv/sWXFXJ7UF4/cLLHxAFmcoxk/iKChqhtiB2BdZZA3QMRqDfk8WyX/JA0Fh7/te7Kls1s1Rn5Pkv7ggNn"
    "6EuauVI7Euh1HVOwOPUZVJNY/gfeLJhNIm8W4qvJL02Lgbwxfa+2zxhCv7Scj7GZQeajL3TY+7Dsctx+0MTA8IumAbD2QycJ"
    "5g6DuR0wfxjMV8GUL6MGoHvfTTEktOoAdPs9laCdDAnUfmclwYYEYt9fCTCWWdjhmH9VM27wXQilP2XwsbOJCG7xPeaezAZ7"
    "Ga/ofGvTDRa85JkG+2bMWMDAwwjwsB8gBl05aAvm5Jzfzg0FIn8B4jiYijbUl2K+o/aQBJA76eyVhLhzx0EEorptqb64q8OJ"
    "0Er7BBDfCqi8uZM9vLEPEehlAedtsPG1nzePvdPRNNPnzQ/6vHnhHt78gOtN8jbY0NrPGxHpaEYvGAhoFxtJVs5jda9VcDFy"
    "+nH61KY8HqxKLm607yrkx2fdwz+yZVlK9Ji//WbKZ0h5+sAMBjqpj3+wpjVoBWUFbXdU4t5T5/RqdU9jqfslwL3cK+v7EacA"
    "oSdvHx8G40/r5Viavs7PzSl9juIKrUnx2haPKiE7JGJd0n7Jp7dqei/+WC2tBTtre7jOdDasO2+n7ghJnGbK2/W6WmIRZSmt"
    "Rdxx1UfQDzwMp6b93k0rVUN4rW8df60KsrMJpUo32ecZav8s6VSZnR5astWnVYdv3zP0GmddeegDQ/zsGisR9Qvo/wHPFwaQ";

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
    return QShader::fromSerialized(QByteArray::fromBase64(packs[size_t(shader)].toByteArray()));
#else
    Q_UNUSED(shader);
    return {};
#endif
}

bool glesCompactRequested()
{
#if defined(Q_OS_ANDROID)
    static const bool enabled = qEnvironmentVariableIntValue("QSG_GPU_GLES_COMPACT") == 1;
    return enabled;
#else
    return false;
#endif
}

bool texturePipelineDeferralRequested()
{
    static const bool enabled = qEnvironmentVariableIntValue("QSG_GPU_DEFER_TEXTURE_PIPELINES") == 1;
    return enabled;
}

bool desktopGlSimpleFillRequested(const QRhi *rhi)
{
#ifdef Q_OS_WIN
    static const bool enabled = qEnvironmentVariableIntValue("QSG_GPU_GL_SIMPLE_FILL") == 1
            && texturePipelineDeferralRequested();
    return enabled && rhi->backend() == QRhi::OpenGLES2;
#else
    Q_UNUSED(rhi);
    return false;
#endif
}

QShader loadDesktopGlSimpleFillShader()
{
#ifdef Q_OS_WIN
    constexpr char pack[] =
    "AAAM6niclVdbb9s2FGa6DeuEISi6Ys8cNgxS5zi6WBfPS7e1wIC+BUXfhsKQLToVIku2RHlSBv+l/Yn9sO0cUhf6liYElIjk"
    "953znQuphBCiEUI+b56nZEOmpISfhDyB57P/mkGOjHMBnpOMJPDkjQlyH+WFoNySmKQkItdAiskS1r9B8n3EbwWxANICaCEQ"
    "QyAWjcwv7qOewfMcaEi5IW8eI1c1cd7JfQ0JWoiV1d4KafSovKegOSQcHkJ+39vbGV8KcE4YpJS36mA8O6boa1GkdzvgZ6fA"
    "2k6RnsNDFfs74wXklAu9jLwVRWKkakg/nCKddxV9r8D1U/An5K6Jf3AKogk7XNRMQsxTwf1GjuTygeNMPmf/9Etf/fv9huVF"
    "nKV05JiaVvC8nHN6ncdL7W+Nwtiw+YjmbM4n/bTcvOsWyjjldJ4lWa7MCx5y9jaNWKUs3sZp9L5dWSRZyOmdYpRVPA8n2nai"
    "aUlYZyXXZ0CI0xt6Re0BmIxAoQFSwihLk5rOysWC5ULq63LRqMUZjUIe/vkBTNGV3OxNJtk85BjtFXUMGqfo2qababmZHIGA"
    "O1iR8hZ5ePNGhnkUKG2NwNb8FGpkQNgQNUDLxi/mBDUfg7s9vEEX0eI6zMNlAQFtsjiiyzBOdaOvlE2jCpjRH1GlY1DGRNmp"
    "5U6t7nRRwV6nHDfiBdX1Xt+woj9S23VLg353Rb3SECDpF0fOeJmnkrpV+iaM4hhMN3UYisooVusPQ7WXhM6VkIIF6ftk6jm9"
    "rBWI+YWaQ3NfRIsdT7olia9V/C4HBzDAp9A6rHrutntjScEewL07xgXpAOhEyY3O4IH4wHms+MDpBNSPFa9w/7pHfCtqq5Qk"
    "F1E5apUixmExnBW6HlVQpJfQc8PaoBcU57WcV4balCtsV3zTkXwJDV3pCUtv+EddrgJvIM0YAzoejuXwR75rj2zf9AM/cFzL"
    "tix35AcuuzB9wJ20VQ0aCQ+1pWpdg1Qdo1thSMppNOhPMoZchfNs1ca2hmRcQqzoHyY10HNDrtQd2Ry6Kr2II9bz6wYt+JXC"
    "r47wZ1mW0KnlW1hc+gq7Z3dj3B8mhO2fI0QAFQIQzYe/q090b0NBayqycRj4Ow7Hhw4DH9gYsvAoXj7tUpD6cLZ98tIsX4bJ"
    "Tm/GBVdFBP7x26NgN0uW8gIsz5NwudLnLE70HHoX8ms77jjwx6blBb5n26ZvOpbtQjM5Q3NArQBO6WTP3rTgDPvAGrrQYWPP"
    "hgYbe9B1DRmq2Lrcp952GmCe5TrcnSm2woCuseyX0jZ4N9F7J/wCfB3qWMLXAtr3FroFGwXiEeweJlPWdtw8K3SggPECvjD4"
    "pljEXOK3JOP6etAQxSnHNCETPLQOWt7JMs5Ewab2yAWTs+64vIIga+OUPIQD6Fc5szB+vCJh6ef2MGBBxNJAGIe+OkDXh+j6"
    "MEy8RtZoZi3vsvzwLgzDBocpwRuiyckATqhy1cBN48Al41qe47quNXJtz/F8KwjgqvEOPsgv2+pjNvEKRTmX4KutuCzzVhP/"
    "0eBfAurfev8DQdfS6Q==";
    static const QShader shader = QShader::fromSerialized(QByteArray::fromBase64(pack));
    return shader;
#else
    return {};
#endif
}

bool supportsDesktopGlSimpleFill(const PrimRecord &prim)
{
    const auto kind = MaterialKind(prim.kindTex & 0xffu);
    return kind == MaterialKind::FlatColor
            || (kind == MaterialKind::RoundedRect && prim.extra[0] == 0.0f
                && std::bit_cast<quint32>(prim.extra[3]) == 0u);
}

bool supportsCompactGlesMaterial(quint32 kindTex)
{
    switch (MaterialKind(kindTex & 0xffu)) {
    case MaterialKind::FlatColor:
    case MaterialKind::RoundedRect:
    case MaterialKind::Slow:
        return true;
    case MaterialKind::Texture:
    case MaterialKind::AtlasTexture:
    case MaterialKind::SdfText:
        return ((kindTex >> 8u) & 0xfu) < 3u;
    default:
        return false;
    }
}

struct GlesVertexRecords {
    std::unique_ptr<QRhiTexture> prims;
    std::unique_ptr<QRhiTexture> states;
    std::unique_ptr<QRhiTexture> roots;
    std::unique_ptr<QRhiSampler> sampler;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4> pipelines;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4> compactPipelines;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4> basicPipelines;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4> singleSamplerPipelines;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4> scissorPipelines;
    std::array<std::unique_ptr<QRhiGraphicsPipeline>, 4> singleSamplerScissorPipelines;
    unsigned requiredPipelines = 0;
    bool sceneIsBasic = false;
    bool usesOnlyFirstSampler = false;
    bool basicUsesScissor = false;
    bool basicProgramsFailed = false;
    bool sceneIsCompact = false;
    bool compactProgramsFailed = false;

    auto &activePipelines()
    {
        if (!sceneIsBasic)
            return sceneIsCompact ? compactPipelines : pipelines;
        if (basicUsesScissor)
            return usesOnlyFirstSampler ? singleSamplerScissorPipelines : scissorPipelines;
        return usesOnlyFirstSampler ? singleSamplerPipelines : basicPipelines;
    }
};

// Resources are created and released on the renderer's RHI thread.
thread_local std::unordered_map<const Renderer *, GlesVertexRecords> glesRecords;

struct DeferredQuadPipelines {
    quint64 arenaRequired = 0;
    unsigned required = 0;
    unsigned subpixelRequired = 0;
    bool eligible = false;
    bool simpleGlFill = false;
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

// Match ensureBuiltinMaterialPipelines' recipes and keys so both paths can
// reuse the context's native pipelines. Do not prime its shader-load sentinel.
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

    QShader quadFragment(bool noClip, bool subpixel) const
    {
        const QLatin1StringView name("uberquad");
        if (subpixel) {
            return shader(name, noClip
                ? (red ? QLatin1StringView("_subpixel_noclip.frag.qsb") : QLatin1StringView("_subpixel_noclip_a.frag.qsb"))
                : (red ? QLatin1StringView("_subpixel.frag.qsb") : QLatin1StringView("_subpixel_a.frag.qsb")));
        }
        return shader(name, noClip
            ? (red ? QLatin1StringView("_noclip.frag.qsb") : QLatin1StringView("_noclip_a.frag.qsb"))
            : (red ? QLatin1StringView(".frag.qsb") : QLatin1StringView("_a.frag.qsb")));
    }

    QRhiGraphicsPipeline *create(const QShader &vertex, const QShader &fragment,
                                 const QRhiVertexInputLayout &layout,
                                 QRhiGraphicsPipeline::Topology topology, bool opaque,
                                 bool subpixel = false, QRhiGraphicsPipeline::Flags flags = {}) const
    {
        if (!vertex.isValid() || !fragment.isValid())
            return nullptr;
        auto pipeline = std::unique_ptr<QRhiGraphicsPipeline>(rhi->newGraphicsPipeline());
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = !opaque;
        if (subpixel)
            blend.dstColor = QRhiGraphicsPipeline::OneMinusSrc1Color;
        pipeline->setFlags(flags);
        pipeline->setTopology(topology);
        pipeline->setDepthTest(true);
        pipeline->setDepthWrite(opaque);
        pipeline->setDepthOp(QRhiGraphicsPipeline::Less);
        pipeline->setTargetBlends({blend});
        pipeline->setVertexInputLayout(layout);
        pipeline->setShaderStages({{QRhiShaderStage::Vertex, vertex},
                                   {QRhiShaderStage::Fragment, fragment}});
        pipeline->setShaderResourceBindings(srb);
        pipeline->setRenderPassDescriptor(target.rpDesc);
        pipeline->setSampleCount(target.rt->sampleCount());
        return pipeline->create() ? pipeline.release() : nullptr;
    }

    QRhiGraphicsPipeline *quad(bool opaque, bool noClip, bool subpixel = false, bool simpleFill = false) const
    {
        simpleFill = simpleFill && noClip && !subpixel;
        // Bit 23 is free for the single-sample passes that can use the alternate shader.
        const quint64 key = passKey | (opaque ? 1u : 0u) | (noClip ? 0x80u : 0u)
                | (subpixel ? 2u : 0u) | (simpleFill ? 0x800000u : 0u);
        const auto found = shared->quadPipelines.constFind(key);
        if (found != shared->quadPipelines.constEnd()) {
            if (simpleFill && !found.value())
                return quad(opaque, noClip);
            return found.value();
        }

        const auto vertex = shader(QLatin1StringView("uberquad"), subpixel
                ? (vertexClipping ? QLatin1StringView("_subpixel.vert.qsb") : QLatin1StringView("_subpixel_fragclip.vert.qsb"))
                : (vertexClipping ? QLatin1StringView(".vert.qsb") : QLatin1StringView("_fragclip.vert.qsb")));
        const auto fragment = simpleFill ? loadDesktopGlSimpleFillShader() : quadFragment(noClip, subpixel);
        auto *pipeline = create(vertex, fragment, {},
                                QRhiGraphicsPipeline::TriangleStrip, opaque, subpixel);
        if (pipeline || subpixel || simpleFill)
            shared->quadPipelines.insert(key, pipeline);
        if (pipeline)
            qCDebug(lcGpuRenderer, "created quad pipeline on demand (opaque=%d noclip=%d subpixel=%d solid-fill=%d)",
                    opaque, noClip, subpixel, simpleFill);
        else if (simpleFill)
            return quad(opaque, noClip);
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
    // The factory handles QSG_RENDERER. Select the GLES layout only when the
    // original vertex path is not supported by this device.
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

bool usesGlesOrderBuffer(const QRhiBuffer *buffer)
{
    return buffer && buffer->usage().testFlag(QRhiBuffer::VertexBuffer);
}

bool usesGlesOutlineMaterial(const QRhi *rhi, const QVarLengthArray<BuiltPrim, 16> &built)
{
    return !built.isEmpty()
            && (built.front().prim.kindTex & 0xffu) == quint32(MaterialKind::SdfTextOutline)
            && glesCompactRequested() && usesGlesRecords(rhi);
}

bool readPlainRectColor(const QSGGeometryNode &node, const PrimRecord &prim, quint32 *packedColor)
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
    const float x0 = prim.rect[0], y0 = prim.rect[1];
    const float x1 = x0 + prim.rect[2], y1 = y0 + prim.rect[3];
    if (!(x0 < x1 && y0 < y1))
        return false;

    unsigned corners = 0;
    const auto pack = [](const QSGGeometry::ColoredPoint2D &vertex) {
        return quint32(vertex.r) | (quint32(vertex.g) << 8) | (quint32(vertex.b) << 16)
                | (quint32(vertex.a) << 24);
    };
    const quint32 color = pack(vertices[0]);
    std::array<unsigned, 4> stripCorners;
    for (size_t i = 0; i < order.size(); ++i) {
        if (order[i] >= order.size())
            return false;
        const auto &v = vertices[order[i]];
        if ((v.x != x0 && v.x != x1) || (v.y != y0 && v.y != y1) || pack(v) != color)
            return false;
        stripCorners[i] = unsigned(v.x == x1) + 2 * unsigned(v.y == y1);
        corners |= 1u << stripCorners[i];
    }
    if (corners != 0xf || (stripCorners[1] ^ stripCorners[2]) != 3)
        return false;
    *packedColor = color;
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
                         quint32 first, quint32 count, int recordBytes)
{
    const int texelsPerRecord = recordBytes / 16;
    while (count) {
        const int col = first % RecordsPerRow;
        const int row = first / RecordsPerRow;
        const int rows = col == 0 && count >= RecordsPerRow ? int(count / RecordsPerRow) : 1;
        const int width = rows > 1 ? RecordsPerRow : qMin(int(count), RecordsPerRow - col);
        const int records = width * rows;
        const auto bytes = data.subspan(size_t(first) * recordBytes, size_t(records) * recordBytes);
        QRhiTextureSubresourceUploadDescription upload(bytes.data(), quint32(bytes.size()));
        upload.setSourceSize({width * texelsPerRecord, rows});
        upload.setDestinationTopLeft({col * texelsPerRecord, row});
        entries.append({0, 0, upload});
        first += records;
        count -= records;
    }
}

void uploadRecordChanges(QRhiResourceUpdateBatch *rub, QRhiTexture *texture, QRhiBuffer *buffer,
                         std::span<const std::byte> data, int recordBytes, DirtyRange &ranges, bool full)
{
    const size_t count = data.size() / recordBytes;
    if (!count || (!full && !ranges.isValid()))
        return;
    RecordUploads entries;
    const auto upload = [&](quint32 first, quint32 last) {
        const quint32 length = last - first + 1;
        if (buffer) {
            const size_t offset = size_t(first) * recordBytes;
            const auto bytes = data.subspan(offset, size_t(length) * recordBytes);
            rub->uploadStaticBuffer(buffer, quint32(offset), quint32(bytes.size()), bytes.data());
        }
        appendRecordUploads(entries, data, first, length, recordBytes);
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
} // namespace

struct GraphicsTable {
    explicit GraphicsTable(int scenes) : sceneSlots(scenes) {}
    std::unique_ptr<QRhiShaderResourceBindings> srb;
    QBitArray sceneSlots;
    QSGAreaAllocator textureSlots { QSize(texturesPerPage, 1) };
    const Renderer *exclusiveOwner = nullptr;
    qsizetype uploadedSamplers = 0;
};

// Each scene occupies one uniform slot and six consecutive storage slots.
// The first table also provides the layout for the shared graphics pipelines.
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

// Shared pipelines need a layout that outlives every individual layer. Probe
// the complete layout because the per-type QRhi limits are independent.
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
        // Bound the descriptor allocation on devices with a shared heap.
        // Each scene reserves a uniform descriptor and six storage descriptors.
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

    // 2D-in-3D (Quick 3D embedding) and multiview rendering stay on the batch
    // renderer; the experiment only targets plain 2D window content.
    if (renderMode != QSGRendererInterface::RenderMode2D)
        return false;

    // Compute is QRhi's documented gate for StorageBuffer usage. Instancing
    // is the foundation of the draw submission model.
    if (!rhi->isFeatureSupported(QRhi::Compute) || !rhi->isFeatureSupported(QRhi::Instancing))
        return false;

    // Quad draws pass their starting index in the order buffer to the vertex shader.
    const bool gles = usesGlesRecords(rhi);
    if (!gles && (!rhi->isFeatureSupported(QRhi::PushConstants)
            || rhi->resourceLimit(QRhi::MaxPushConstantsSize) < int(sizeof(quint32))))
        return false;

    if (gles && (!qEnvironmentVariableIsEmpty("QSG_NO_DEPTH_BUFFER")
                 || !rhi->isTextureFormatSupported(QRhiTexture::RGBA32UI)
                 || rhi->resourceLimit(QRhi::TextureSizeMax) < 5 * RecordsPerRow))
        return false;

    // The combined limit counts prim and state once per stage.
    if ((!gles && rhi->resourceLimit(QRhi::MaxVertexStorageBuffers) < quadVertexStorageBlocks)
            || rhi->resourceLimit(QRhi::MaxFragmentStorageBuffers) < quadFragmentStorageBlocks
            || rhi->resourceLimit(QRhi::MaxCombinedStorageBuffers)
                    < (gles ? quadFragmentStorageBlocks : quadCombinedStorageBlocks)
            || rhi->resourceLimit(QRhi::MaxStorageBufferBindings) <= gradientBufferBinding)
        return false;

    return true;
}

// One SharedState per render context; layer renderers share their window
// renderer's instance. Each render thread works on its own context, so the
// mutex only guards the map itself.
static QHash<QSGDefaultRenderContext *, SharedState *> g_sharedStates;
static QMutex g_sharedStatesMutex;

SharedState *acquireSharedState(QSGDefaultRenderContext *ctx, QRhi *rhi)
{
    QMutexLocker lock(&g_sharedStatesMutex);
    SharedState *&s = g_sharedStates[ctx];
    if (!s)
        s = new SharedState;
    if (s->rhi != rhi) {
        // The context was reinitialized with a new QRhi (or this is the
        // first renderer); any old objects belong to a dead device.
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
    for (QRhiGraphicsPipeline *p : std::as_const(quadPipelines))
        delete p;
    quadPipelines.clear();
    for (QRhiGraphicsPipeline *p : std::as_const(arenaPipelines))
        delete p;
    arenaPipelines.clear();
    delete bindlessCullPipeline;
    bindlessCullPipeline = nullptr;
    delete cullTable;
    cullTable = nullptr;
    cullTableOwner = nullptr;
    bindlessCullAttempted = false;
    delete layerAtlas;
    layerAtlas = nullptr;
    qDeleteAll(graphicsTables);
    graphicsTables.clear();
    bindlessSamplers.clear();
    bindlessLayout = nullptr;
    vs = fs = fsNoClip = {};
    subpixelVs = subpixelFs = subpixelFsNoClip = {};
    delete cullFlagsPipeline;
    cullFlagsPipeline = nullptr;
    delete cullScanPipeline;
    cullScanPipeline = nullptr;
    delete cullScatterPipeline;
    cullScatterPipeline = nullptr;
    for (QRhiSampler *smp : std::as_const(samplers))
        delete smp;
    samplers.clear();
    delete dummyTexture;
    dummyTexture = nullptr;
    dummyTextureUploaded = false;
    ++generation;
}

Renderer::Renderer(QSGDefaultRenderContext *ctx, QSGRendererInterface::RenderMode renderMode)
    : QSGRenderer(ctx)
    , m_context(ctx)
{
    // Only RenderMode2D reaches this renderer; see isSupported().
    Q_UNUSED(renderMode);
    m_rhi = m_context->rhi();
    // Disjoint generation ranges per renderer, so that a cached generation
    // never matches a later renderer allocated at the same address.
    static std::atomic<quint32> generationSeed{ 0 };
    m_contentGeneration = quint64(generationSeed.fetch_add(1, std::memory_order_relaxed) + 1) << 32;
    Q_ASSERT(m_rhi);
    const bool gles = usesGlesRecords(m_rhi);
    m_subpixelTextSupported = !gles && m_context->supportsSubpixelTextQuads();
    m_shared = acquireSharedState(ctx, m_rhi);
    // Fixed vertex clipping reads the clip block in both stages.
    m_vertexClipping = m_shared->bindlessLayout
            || (m_rhi->resourceLimit(QRhi::MaxVertexStorageBuffers) > quadVertexStorageBlocks
                && m_rhi->resourceLimit(QRhi::MaxCombinedStorageBuffers) > quadCombinedStorageBlocks);
    m_sharedGeneration = m_shared->generation;

    // The arena path passes the record index through firstInstance, read
    // back through a per-instance attribute over an identity buffer (instance
    // rate fetches honor the base instance everywhere, gl_InstanceIndex does
    // not on D3D and GL). Without base instances the nodes take the slow path.
    m_arenaSupported = !gles && arenaRequested() && m_rhi->isFeatureSupported(QRhi::BaseInstance);

    // GPU culling compacts quad runs to the visible prims via a compute
    // pass and indirect draws with firstInstance = 0. Compute is already
    // a hard requirement.
    // Below a quad-prim threshold the pass costs more CPU than it saves;
    // QSG_GPU_CULL=0 disables it entirely. QSG_GPU_CULL_THRESHOLD sets the
    // minimum quad count; 0 removes the size restriction.
    // Not latched: in-process A/B harnesses switch it between jobs.
    const int storageBufferBindings = m_rhi->resourceLimit(QRhi::MaxStorageBufferBindings);
    m_cullEnabled = !gles && qgetenv("QSG_GPU_CULL") != "0"
            && m_rhi->isFeatureSupported(QRhi::DrawIndirect)
            && storageBufferBindings > cullChunkBufferBinding;
    bool thresholdOk = false;
    const quint32 threshold = qgetenv("QSG_GPU_CULL_THRESHOLD").toUInt(&thresholdOk);
    m_cullThreshold = thresholdOk ? threshold : 4096;
    // Arena draws can use a non-zero firstInstance. Fall back to direct
    // draws when this is unsupported in indirect commands.
    m_arenaMdiEnabled = qgetenv("QSG_GPU_MDI") != "0"
            && m_rhi->isFeatureSupported(QRhi::DrawIndirect)
            && m_rhi->isFeatureSupported(QRhi::BaseInstanceIndirect);
    m_arenaIcbEnabled = m_arenaMdiEnabled && qgetenv("QSG_GPU_MDI_ICB") != "0";
    m_curveUnified = qgetenv("QSG_GPU_CURVE_UNIFIED") != "0";
    // 1 = window swapchain only; 2 = also texture render targets (layers,
    // item grabs), for verification through grabToImage.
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

// Promotes the given node to a root when the subtree is heavy enough that
// per-node state patches would be slower than one root-matrix patch. The
// renderable count is maintained by the nodes themselves (the same count the
// batch renderer bases its batch roots on), so this is O(1) and can run on
// every matrix change.
void Renderer::maybePromoteToRoot(QSGNode *node)
{
    if (subtreeRenderableCount(node) < rootPromotionThreshold
            || m_promotedRoots.contains(node)) {
        return;
    }

    m_promotedRoots.insert(node);
    // The structural walk re-anchors the subtree's states to the new
    // root slot; geometry/material dirt stays for it to reclassify.
    m_needsStructuralUpdate = true;
    m_dirtyStateRoots.clear();
    qCDebug(lcGpuRenderer, "promoted transform node %p to a root", node);
}

void Renderer::nodeChanged(QSGNode *node, QSGNode::DirtyState state)
{
    // Keeps the preprocess set and sceneGraphChanged() emission working.
    QSGRenderer::nodeChanged(node, state);

    if ((state & QSGNode::DirtyForceUpdate) && node != rootNode()
            && node->type() == QSGNode::RootNodeType) {
        // Layers mark their root like this around rendering the subtree with
        // their own renderer, for renderers that keep state in the nodes. This
        // one derives its records from the tree and prepares render nodes
        // every frame, and changes inside the subtree arrive as notifications
        // of their own. A full rebuild here would happen on every frame in
        // which any layer updates.
        state.setFlag(QSGNode::DirtyForceUpdate, false);
        if (!state)
            return;
    }

    if (state & (QSGNode::DirtyNodeAdded | QSGNode::DirtyNodeRemoved | QSGNode::DirtySubtreeBlocked
                 | QSGNode::DirtyGeometry | QSGNode::DirtyMaterial | QSGNode::DirtyForceUpdate)) {
        ++m_contentGeneration;
    }

    if (state & QSGNode::DirtyForceUpdate) {
        m_needsFullRebuild = true;
        m_dirtyStateRoots.clear();
        m_dirtyPrimNodes.clear();
        return;
    }

    // Add/remove/blocked changes are handled by the reuse-aware structural
    // walk: unchanged nodes keep their record spans, everything else is
    // re-derived from the live tree next frame. Geometry/material dirt must
    // survive until then (the walk consults it to decide span reuse); state
    // dirt need not, since the walk re-compares every state record anyway.
    if (state & (QSGNode::DirtyNodeAdded | QSGNode::DirtyNodeRemoved
                 | QSGNode::DirtySubtreeBlocked)) {
        m_needsStructuralUpdate = true;
        m_dirtyStateRoots.clear();
        if (state & QSGNode::DirtyNodeRemoved) {
            // Only the subtree root is notified and node pointers may be
            // reused by new allocations before the next frame, so every
            // pointer-keyed map entry below it must go now, while the
            // subtree is still intact.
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

    if ((state & (QSGNode::DirtyMatrix | QSGNode::DirtyOpacity)) && !m_needsStructuralUpdate
            && (m_dirtyStateRoots.empty() || m_dirtyStateRoots.back() != node)) {
        m_dirtyStateRoots.push_back(node);
    }

    if (state & (QSGNode::DirtyGeometry | QSGNode::DirtyMaterial)) {
        if (node->type() == QSGNode::GeometryNodeType) {
            m_dirtyPrimNodes.insert(static_cast<QSGGeometryNode *>(node));
        } else if (node->type() == QSGNode::RenderNodeType) {
            const auto it = m_nodeToSlow.constFind(node);
            if (it != m_nodeToSlow.constEnd())
                m_slowElems[it.value()].needsPrepare = true;
        } else {
            // e.g. a clip node's geometry changed; the walk re-pushes and
            // re-resolves every clip.
            m_needsStructuralUpdate = true;
            m_dirtyStateRoots.clear();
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
            m_roots[it.value()].node = nullptr; // slot leaks until a rebuild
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
    // Pipelines, samplers, the dummy texture and shaders are owned by the
    // shared state; only drop this renderer's references here.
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
    delete m_primBuf;
    m_primBuf = nullptr;
    delete m_stateBuf;
    m_stateBuf = nullptr;
    delete m_orderBuf;
    m_orderBuf = nullptr;
    delete m_gradientBuf;
    m_gradientBuf = nullptr;
    delete m_clipBuf;
    m_clipBuf = nullptr;
    delete m_rootBuf;
    m_rootBuf = nullptr;
    delete m_viewUbuf;
    m_viewUbuf = nullptr;
    m_viewDataCacheValid = false;
    for (QRhiIndirectCommandBuffer *icb : m_arenaSpanIcbs)
        delete icb;
    m_arenaSpanIcbs.clear();
    delete m_tilePipeline;
    m_tilePipeline = nullptr;
    delete m_tileSrb;
    m_tileSrb = nullptr;
    m_tileSrbDirty = false;
    delete m_tileUbuf;
    m_tileUbuf = nullptr;
    delete m_tileHeaderBuf;
    m_tileHeaderBuf = nullptr;
    delete m_tileEntryBuf;
    m_tileEntryBuf = nullptr;
    delete m_tileInvBuf;
    m_tileInvBuf = nullptr;
    m_tiledThisFrame = false;
    delete m_cullFlagsSrb;
    m_cullFlagsSrb = nullptr;
    delete m_cullScanSrb;
    m_cullScanSrb = nullptr;
    delete m_cullScatterSrb;
    m_cullScatterSrb = nullptr;
    delete m_culledOrderBuf;
    m_culledOrderBuf = nullptr;
    delete m_indirectBuf;
    m_indirectBuf = nullptr;
    delete m_cullRunBuf;
    m_cullRunBuf = nullptr;
    delete m_cullUbuf;
    m_cullUbuf = nullptr;
    delete m_cullScratchBuf;
    m_cullScratchBuf = nullptr;
    delete m_cullChunkBuf;
    m_cullChunkBuf = nullptr;
    delete m_arenaVbuf;
    m_arenaVbuf = nullptr;
    delete m_arenaInstanceBuf;
    m_arenaInstanceBuf = nullptr;
    delete m_arenaIndirectBuf;
    m_arenaIndirectBuf = nullptr;
    delete m_arenaIbuf;
    m_arenaIbuf = nullptr;
    delete m_slowVbuf;
    m_slowVbuf = nullptr;
    delete m_slowIbuf;
    m_slowIbuf = nullptr;
    delete m_slowUbuf;
    m_slowUbuf = nullptr;
    for (SlowElement &e : m_slowElems) {
        delete e.srb;
        e.srb = nullptr;
        e.pipeline = nullptr;
        e.needsPrepare = true;
    }
    for (QRhiGraphicsPipeline *p : std::as_const(m_slowPipelines))
        delete p;
    m_slowPipelines.clear();
    for (QRhiGraphicsPipeline *p : std::as_const(m_stencilPipelines))
        delete p;
    m_stencilPipelines.clear();
    m_stencilChains.clear();
    delete m_stencilSrb;
    m_stencilSrb = nullptr;
    delete m_stencilVbuf;
    m_stencilVbuf = nullptr;
    delete m_stencilIbuf;
    m_stencilIbuf = nullptr;
    delete m_stencilUbuf;
    m_stencilUbuf = nullptr;
    m_stencilSrbDirty = false;
    for (QSGMaterialShader *s : std::as_const(m_slowShaders))
        delete s;
    m_slowShaders.clear();
    for (QRhiSampler *s : std::as_const(m_slowSamplers))
        delete s;
    m_slowSamplers.clear();
    memset(m_arenaPipelines, 0, sizeof(m_arenaPipelines)); // shared-owned
    m_pipelineRpDesc = nullptr;
    m_pipelineSampleCount = 0;
    m_fullUploadPending = true;
}

// True when the matrix maps axis-aligned rectangles in the XY plane to
// axis-aligned rectangles (allowing 90-degree rotations), with no projection.
static bool mapsAabbToAabb(const float *m) // column-major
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

// The RoundedRect gradient reference in extra[3]: stop offset (in units of
// four words) << 9 | stop count << 1 | vertical.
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

// The scale-derived record parameters (see refreshScaleDependentPrims) use
// the determinant, which translation and rotation leave unchanged.
static bool sameScale(const QMatrix4x4 &a, const QMatrix4x4 &b)
{
    const float da = float(qAbs(a.determinant()));
    const float db = float(qAbs(b.determinant()));
    return da == db || qFuzzyCompare(da, db);
}

// Whether a state change from oldXform (column-major, as stored in
// NodeStateRecord) to newLocal, under the same root, changes the scale
// derived parameters of a span of the given kind (the first record's kind
// decides, as in refreshScaleDependentPrims).
static bool stateChangeAffectsScale(quint32 kind, const float *oldXform,
                                    const QMatrix4x4 &newLocal)
{
    if (!isScaleDependentKind(kind))
        return false;
    QMatrix4x4 oldLocal;
    memcpy(oldLocal.data(), oldXform, 16 * sizeof(float));
    // det(root * local) = det(root) * det(local)
    return !sameScale(oldLocal, newLocal);
}

static bool ensureBufferCapacity(QRhi *rhi, QRhiBuffer *&buf, QRhiBuffer::Type type,
                                 QRhiBuffer::UsageFlags usage, quint32 neededSize, bool &changed);

// ---- Slow path: conventional per-element rendering through the material's
// ---- own QSGMaterialShader, for everything the fast paths do not classify.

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
    default: return false; // triangle fan and legacy modes stay unsupported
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

// Records a slow element for either a geometry node with an unclassified
// material or a QSGRenderNode. Returns false when even the slow path cannot
// draw it (unsupported topology or attribute types).
bool Renderer::addSlowElement(QSGGeometryNode *gn, QSGRenderNode *rn, const BuildContext &ctx)
{
    SlowElement e;
    e.node = gn;
    e.renderNode = rn;
    // Axis-aligned chain entries clip via scissor; transformed rectangles and
    // arbitrary clip shapes are stamped into the stencil buffer and tested.
    e.stencil = ctx.clipIndex != ClipNone && ctx.clipIndex != ClipUnsupported
            && m_clipChainHasNonAabb[ctx.clipIndex];

    if (gn) {
        const QSGGeometry *g = gn->geometry();
        if (g->vertexCount() == 0)
            return true; // nothing to draw, but handled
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
        const quint8 *vsrc = static_cast<const quint8 *>(
                const_cast<QSGGeometry *>(g)->vertexData());
        m_slowVertexData.insert(m_slowVertexData.end(), vsrc, vsrc + e.vbCapacity);

        e.indexCount = quint32(g->indexCount());
        if (e.indexCount > 0) {
            e.indexFormat = g->indexType() == QSGGeometry::UnsignedIntType
                    ? QRhiCommandBuffer::IndexUInt32 : QRhiCommandBuffer::IndexUInt16;
            while (m_slowIndexData.size() % 4 != 0)
                m_slowIndexData.push_back(0);
            e.ibOffset = quint32(m_slowIndexData.size());
            e.ibCapacity = e.indexCount
                    * (e.indexFormat == QRhiCommandBuffer::IndexUInt32 ? 4 : 2);
            const quint8 *isrc = static_cast<const quint8 *>(
                    const_cast<QSGGeometry *>(g)->indexData());
            m_slowIndexData.insert(m_slowIndexData.end(), isrc, isrc + e.ibCapacity);
        }
    }

    NodeStateRecord state;
    memcpy(state.xform, ctx.local.constData(), 16 * sizeof(float));
    state.opacity = ctx.opacity;
    state.clipIndex = ctx.clipIndex;
    state.rootIndex = ctx.rootSlot;
    state.flags = 0;
    e.stateIndex = quint32(m_states.size());
    m_states.push_back(state);

    e.primIndex = quint32(m_prims.size());
    const quint32 slowIndex = quint32(m_slowElems.size());

    PrimRecord prim = {};
    prim.stateIndex = e.stateIndex;
    prim.kindTex = quint32(MaterialKind::Slow);
    m_prims.push_back(prim);
    m_primTex.push_back(TexRef());
    m_primIsOpaque.push_back(0); // slow content always draws in the alpha pass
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
    if (clipIndex == ClipNone || clipIndex >= quint32(m_resolvedClipDeviceRects.size()))
        return QRhiScissor(vr.x(), deviceRect().bottom() - vr.bottom(), vr.width(), vr.height());

    // Intersect the axis-aligned entries of the chain; rects are in
    // QRhiScissor's bottom-left integer convention already. Non-scissorable
    // entries (null device rect) are skipped: the stencil test handles them.
    QRect r(vr.x(), deviceRect().bottom() - vr.bottom(), vr.width(), vr.height());
    for (quint32 i = clipIndex; i != ClipNone; i = m_resolvedClips[i].parentIndex) {
        if (!m_resolvedClipDeviceRects[i].isNull())
            r &= m_resolvedClipDeviceRects[i];
    }
    return QRhiScissor(r.x(), r.y(), r.width(), r.height());
}

void Renderer::prepareRenderNode(SlowElement &e)
{
    QSGRenderNodePrivate *rd = QSGRenderNodePrivate::get(e.renderNode);
    const NodeStateRecord &state = m_states[e.stateIndex];

    QMatrix4x4 local;
    memcpy(local.data(), state.xform, 16 * sizeof(float));
    rd->m_localMatrix = m_roots[state.rootIndex].abs * local;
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

    // Set up the QSGRenderer state that QSGMaterialShader::RenderState reads.
    QMatrix4x4 local;
    memcpy(local.data(), nsr.xform, 16 * sizeof(float));
    m_current_model_view_matrix = m_roots[nsr.rootIndex].abs * local;
    m_current_determinant = m_current_model_view_matrix.determinant();
    m_current_opacity = nsr.opacity;
    m_current_projection_matrix[0] = projectionMatrix(0);
    // Same depth trick as the batch renderer's unmerged path: scale whatever
    // z the material emits into this element's paint-order slice.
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

        // Elements must be null, as documented for updateSampledImage().
        const int count = sd->combinedImageSamplerCount[binding];
        QVarLengthArray<QSGTexture *, 4> textures;
        textures.resize(count, nullptr);
        shader->updateSampledImage(renderState, binding, textures.data(), material, nullptr);

        // Unlike the batch renderer, a missing QSGTexture is not left unbound
        // but gets the dummy, same as a QSGTexture without a QRhiTexture. Warn
        // once per material shader and binding, like the batch renderer does.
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
                    sampler->create();
                    m_slowSamplers.insert(desc, sampler);
                }
            }
            if (!rhiTex) {
                // A QSGTexture may legitimately have no QRhiTexture (e.g. not
                // yet loaded). The dummy is a 2D texture, so that is only
                // wrong when the shader expects something else.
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
            if (!sampler)
                sampler = m_shared->samplers.isEmpty() ? nullptr : m_shared->samplers.constBegin().value();
            texSamplers.append({ rhiTex, sampler });
        }
        if (!texSamplers.isEmpty()) {
            bindings.append(QRhiShaderResourceBinding::sampledTextures(
                    binding, stages, count, texSamplers.constData()));
        }
    }

    m_current_resource_update_batch = nullptr;

    // Elements re-prepare on every transform, opacity or root change, which
    // mostly leaves the bindings as they were. Only differing bindings touch
    // the srb, and when the layout stands only its resources are updated,
    // keeping the native object. (Rebuilt native buffers or textures behind
    // unchanged bindings are picked up by setShaderResources.)
    if (!e.srb) {
        e.srb = m_rhi->newShaderResourceBindings();
        e.srb->setBindings(bindings.cbegin(), bindings.cend());
        if (!e.srb->create()) {
            qCWarning(lcGpuRenderer, "Failed to create slow-path srb");
            delete e.srb; // retried by the next prepare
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
            delete e.srb; // retried by the next prepare
            e.srb = nullptr;
            return;
        }
    }

    // Pipeline state: premultiplied alpha by default; materials flagged with
    // UpdatesGraphicsPipelineState can override blend/cull/color-write.
    // Like the batch renderer, blend when the material asks for it or the
    // inherited opacity is below 1: an opaque material under a translucent
    // item still needs the destination. Opacity changes re-prepare slow
    // elements, so this follows them.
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
    // Blend constants are dynamic state, so retain them per element rather
    // than including them in the shared pipeline key.
    e.blendConstant = ps.blendConstant;

    const QSGGeometry *g = e.node->geometry();
    QRhiGraphicsPipeline::Topology topology = QRhiGraphicsPipeline::Triangles;
    slowTopology(g->drawingMode(), &topology);

    const quint64 stateKey = quint64(ps.blendEnable) | (quint64(ps.srcColor) << 1)
            | (quint64(ps.dstColor) << 7) | (quint64(ps.srcAlpha) << 13)
            | (quint64(ps.dstAlpha) << 19) | (quint64(ps.opColor) << 25)
            | (quint64(quint32(ps.colorWrite.toInt())) << 30) | (quint64(ps.cullMode) << 35)
            | (quint64(ps.separateBlendFactors) << 38) | (quint64(ps.opAlpha) << 40)
            | (quint64(invertFrontFace()) << 44) | (quint64(e.stencil) << 45);
    const SlowPipelineKey key{ shader, quint32(topology), stateKey };
    QRhiGraphicsPipeline *&pipeline = m_slowPipelines[key];
    if (!pipeline) {
        pipeline = m_rhi->newGraphicsPipeline();
        pipeline->setShaderStages({
            { QRhiShaderStage::Vertex, sd->shader(QShader::VertexStage) },
            { QRhiShaderStage::Fragment, sd->shader(QShader::FragmentStage) }
        });
        QRhiVertexInputLayout layout;
        layout.setBindings({ { quint32(g->sizeOfVertex()) } });
        QVarLengthArray<QRhiVertexInputAttribute, 8> attrs;
        quint32 offset = 0;
        for (int i = 0; i < g->attributeCount(); ++i) {
            const QSGGeometry::Attribute &a = g->attributes()[i];
            QRhiVertexInputAttribute::Format fmt = QRhiVertexInputAttribute::Float;
            quint32 sz = 0;
            // Cannot fail: classification already rejected elements with
            // attributes that have no vertex input format.
            [[maybe_unused]] const bool ok = slowVertexInputFormat(a, &fmt, &sz);
            Q_ASSERT(ok);
            attrs.append({ 0, a.position, fmt, offset });
            offset += sz;
        }
        layout.setAttributes(attrs.cbegin(), attrs.cend());
        pipeline->setVertexInputLayout(layout);
        pipeline->setTopology(topology);
        pipeline->setShaderResourceBindings(e.srb);
        pipeline->setRenderPassDescriptor(renderTarget().rpDesc);
        pipeline->setSampleCount(renderTarget().rt->sampleCount());
        pipeline->setDepthTest(true);
        pipeline->setDepthWrite(false);
        pipeline->setDepthOp(QRhiGraphicsPipeline::Less);
        QRhiGraphicsPipeline::Flags flags = QRhiGraphicsPipeline::UsesScissor;
        if (e.stencil) {
            flags |= QRhiGraphicsPipeline::UsesStencilRef;
            pipeline->setStencilTest(true);
            QRhiGraphicsPipeline::StencilOpState stencilOp;
            stencilOp.compareOp = QRhiGraphicsPipeline::Equal;
            stencilOp.failOp = QRhiGraphicsPipeline::Keep;
            stencilOp.depthFailOp = QRhiGraphicsPipeline::Keep;
            stencilOp.passOp = QRhiGraphicsPipeline::Keep;
            pipeline->setStencilFront(stencilOp);
            pipeline->setStencilBack(stencilOp);
        }
        QRhiGraphicsPipeline::TargetBlend blend;
        blend.enable = ps.blendEnable;
        // The enums are defined to be 1:1 with QRhiGraphicsPipeline's.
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
        // Mirrored render targets (layers) flip the winding.
        pipeline->setFrontFace(invertFrontFace() ? QRhiGraphicsPipeline::CW
                                                 : QRhiGraphicsPipeline::CCW);
        if (!pipeline->create()) {
            qCWarning(lcGpuRenderer, "Failed to create slow-path pipeline");
            delete pipeline;
            pipeline = nullptr;
        }
    }
    e.pipeline = pipeline;
    e.needsPrepare = false;
}

void Renderer::prepareSlowElements(QRhiResourceUpdateBatch *rub)
{
    if (m_slowElems.empty())
        return;

    // The per-element uniform slices live in one dynamic buffer; growing it
    // invalidates every srb referencing it.
    bool bufferChanged = false;
    if (!ensureBufferCapacity(m_rhi, m_slowUbuf, QRhiBuffer::Dynamic,
                              QRhiBuffer::UniformBuffer, m_slowUbufBytes, bufferChanged)) {
        m_sceneReady = false;
        return;
    }
    if (bufferChanged)
        markAllSlowElementsDirty();

    // QSGRenderNode promises a prepare() before each render(). The state
    // handed over in QSGRenderNodePrivate lives in the node and is shared
    // with every other renderer drawing it (a layer and the window, say), so
    // it has to be set again each frame too.
    for (SlowElement &e : m_slowElems) {
        if (e.needsPrepare || e.renderNode)
            prepareSlowElement(e, rub);
    }

    prepareStencilChains(rub);
}

// Builds (every frame; clip matrices move with roots) the stencil-stamp draw
// calls for each clip chain used by a stencil-clipped slow element,
// mirroring the batch renderer's updateClipState: refs accumulate across the
// frame, the first shape of a chain Replaces at ref, nested ones test Equal
// and IncrementAndClamp, and content tests Equal against the final value.
void Renderer::prepareStencilChains(QRhiResourceUpdateBatch *rub)
{
    m_stencilChains.clear();
    int refCounter = 0;

    std::vector<quint8> vdata, idata, udata;
    const quint32 ubufAlign = m_rhi->ubufAlignment();

    for (SlowElement &e : m_slowElems) {
        if (!e.stencil)
            continue;
        const quint32 clipIndex = m_states[e.stateIndex].clipIndex;
        auto it = m_stencilChains.find(clipIndex);
        if (it != m_stencilChains.end()) {
            e.stencilRef = it->testRef;
            continue;
        }

        StencilChain chain;
        // Outermost-first for determinism; the intersection is order-agnostic.
        // Walk innermost-to-outermost, appending, then reverse once.
        QVarLengthArray<quint32, 8> recs;
        for (quint32 i = clipIndex; i != ClipNone; i = m_clips[i].parentIndex) {
            if (m_resolvedClipDeviceRects[i].isNull()) // not scissorable
                recs.append(i);
        }
        std::reverse(recs.begin(), recs.end());
        if (recs.isEmpty()) {
            // The chain became fully scissorable again (a moving root can
            // reclassify); ref 0 tests true against the cleared buffer.
            chain.testRef = 0;
            chain.stamped = true;
            e.stencilRef = 0;
            m_stencilChains.insert(clipIndex, chain);
            continue;
        }

        const int base = refCounter + 1;
        for (int j = 0; j < recs.size(); ++j) {
            const ClipRecord &rec = m_clips[recs[j]];
            const QSGGeometry *g = rec.node->geometry();

            StencilDrawCall dc;
            dc.ps = stencilPipelineFor(g, j == 0);
            if (!dc.ps)
                continue;
            dc.stencilRef = j == 0 ? base : base + j - 1;

            const quint32 vbytes = quint32(g->vertexCount()) * quint32(g->sizeOfVertex());
            while (vdata.size() % 4 != 0)
                vdata.push_back(0);
            dc.vbufOffset = quint32(vdata.size());
            const quint8 *vsrc = static_cast<const quint8 *>(
                    const_cast<QSGGeometry *>(g)->vertexData());
            vdata.insert(vdata.end(), vsrc, vsrc + vbytes);
            dc.vertexCount = quint32(g->vertexCount());

            dc.indexCount = quint32(g->indexCount());
            if (dc.indexCount > 0) {
                dc.indexFormat = g->indexType() == QSGGeometry::UnsignedIntType
                        ? QRhiCommandBuffer::IndexUInt32 : QRhiCommandBuffer::IndexUInt16;
                while (idata.size() % 4 != 0)
                    idata.push_back(0);
                dc.ibufOffset = quint32(idata.size());
                const quint32 ibytes = dc.indexCount
                        * (dc.indexFormat == QRhiCommandBuffer::IndexUInt32 ? 4 : 2);
                const quint8 *isrc = static_cast<const quint8 *>(
                        const_cast<QSGGeometry *>(g)->indexData());
                idata.insert(idata.end(), isrc, isrc + ibytes);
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
        if (chain.draws.isEmpty()) {
            chain.testRef = 0;
            chain.stamped = true;
            e.stencilRef = 0;
            m_stencilChains.insert(clipIndex, chain);
            continue;
        }
        chain.testRef = base + chain.draws.size() - 1;
        refCounter = chain.testRef;
        e.stencilRef = chain.testRef;
        m_stencilChains.insert(clipIndex, chain);
    }

    if (m_stencilChains.isEmpty())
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
        // Layout reference only; the real srb is (re)created in
        // prepareStencilChains once the ubuf exists. Make a minimal ubuf now.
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
    // Color writes off; only the stencil buffer is touched.
    QRhiGraphicsPipeline::TargetBlend blend;
    blend.colorWrite = {};
    ps->setTargetBlends({ blend });
    ps->setStencilTest(true);
    QRhiGraphicsPipeline::StencilOpState stencilOp;
    if (first) {
        stencilOp.compareOp = QRhiGraphicsPipeline::Always;
        stencilOp.failOp = QRhiGraphicsPipeline::Keep;
        stencilOp.depthFailOp = QRhiGraphicsPipeline::Keep;
        stencilOp.passOp = QRhiGraphicsPipeline::Replace;
    } else {
        stencilOp.compareOp = QRhiGraphicsPipeline::Equal;
        stencilOp.failOp = QRhiGraphicsPipeline::Keep;
        stencilOp.depthFailOp = QRhiGraphicsPipeline::Keep;
        stencilOp.passOp = QRhiGraphicsPipeline::IncrementAndClamp;
    }
    ps->setStencilFront(stencilOp);
    ps->setStencilBack(stencilOp);
    ps->setTopology(topology);
    ps->setShaderStages({ QRhiShaderStage(QRhiShaderStage::Vertex, m_shared->stencilVs),
                          QRhiShaderStage(QRhiShaderStage::Fragment, m_shared->stencilFs) });
    QRhiVertexInputLayout inputLayout;
    inputLayout.setBindings({ QRhiVertexInputBinding(quint32(g->sizeOfVertex())) });
    inputLayout.setAttributes({ QRhiVertexInputAttribute(0, 0, fmt, 0) });
    ps->setVertexInputLayout(inputLayout);
    ps->setShaderResourceBindings(m_stencilSrb);
    ps->setRenderPassDescriptor(renderTarget().rpDesc);
    ps->setSampleCount(renderTarget().rt->sampleCount());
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
    if (e.stencil) {
        auto it = m_stencilChains.find(m_states[e.stateIndex].clipIndex);
        if (it != m_stencilChains.end() && !it->stamped) {
            stampStencilChain(*it, viewport);
            it->stamped = true;
        }
    }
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
    if (e.stencil) {
        auto it = m_stencilChains.find(clipIndex);
        if (it != m_stencilChains.end()) {
            if (!it->stamped) {
                stampStencilChain(*it, viewport);
                it->stamped = true;
            }
            state.m_stencilEnabled = true;
            state.m_stencilValue = it->testRef;
        }
    }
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

    // Rectangular clips are handled analytically in the fragment shader,
    // under any affine transform. Non-rectangular clip geometry goes through
    // the stencil path: content under it is forced onto the slow path, which
    // stamps the clip shapes into the stencil buffer. Geometry the stencil
    // stamp cannot draw stays unsupported.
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

    const QMatrix4x4 sceneMatrix = m_roots[ctx.rootSlot].abs * ctx.local;
    const bool parentNonAabb = rec.parentIndex != ClipNone
            && m_clipChainHasNonAabb[rec.parentIndex];
    const bool parentNonRect = rec.parentIndex != ClipNone
            && m_clipChainHasNonRect[rec.parentIndex];
    m_clipChainHasNonAabb.push_back(parentNonAabb || !rec.rectangular
                                    || !mapsAabbToAabb(sceneMatrix));
    m_clipChainHasNonRect.push_back(parentNonRect || !rec.rectangular);
    return index;
}

// Resolves one clip into m_resolvedClips / m_resolvedClipDeviceRects (both
// sized to m_clips). Returns false when the clip turned non-scissorable while
// slow elements exist.
bool Renderer::resolveClip(size_t i, const QRect &deviceRect, const QMatrix4x4 &proj,
                           const QMatrix4x4 &invProj)
{
    const ClipRecord &c = m_clips[i];
    const quint32 oldKind = m_resolvedClips[i].kind;

    if (!c.rectangular) {
        // Non-rectangular: stencil-only. Content under this chain always
        // draws through the slow path with a stencil test, so the
        // analytic record is a pass-through (fragment shaders walking
        // the chain from a sibling analytic clip must not reject).
        ResolvedClip &out = m_resolvedClips[i];
        out.rect[0] = out.rect[1] = -1e30f;
        out.rect[2] = out.rect[3] = 1e30f;
        memset(out.inv0, 0, sizeof(out.inv0));
        memset(out.inv1, 0, sizeof(out.inv1));
        memset(out.inv3, 0, sizeof(out.inv3));
        out.parentIndex = c.parentIndex;
        out.kind = 0;
        out.pad0 = out.pad1 = 0;
        m_resolvedClipDeviceRects[i] = QRect();
        return true;
    }

    // Same matrix chain the node updater feeds the batch renderer's
    // updateClipState: projection (native NDC) * clip combined matrix.
    const QMatrix4x4 sceneMatrix = m_roots[c.rootIndex].abs * c.local;
    const QMatrix4x4 m = proj * sceneMatrix;

    const bool noRotate = qFuzzyIsNull(m(0, 1)) && qFuzzyIsNull(m(1, 0));
    const bool isRotate90 = qFuzzyIsNull(m(0, 0)) && qFuzzyIsNull(m(1, 1));
    if ((!noRotate && !isRotate90) || !qFuzzyIsNull(m(3, 0)) || !qFuzzyIsNull(m(3, 1))) {
        // Transformed rectangle: tested analytically in the fragment
        // shader by mapping the scene position back into clip space.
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
        // The slow path cannot scissor this; if a previously axis-aligned
        // chain turned non-AABB under a moving root, reclassify.
        if (!m_clipChainHasNonAabb[i]) {
            m_clipChainHasNonAabb[i] = 1;
            if (!m_slowElems.empty())
                return false; // full rebuild re-evaluates slow elements
        }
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

    // Bottom-left-origin integer rect, like QRhiScissor. Chains are
    // walked (not pre-intersected) both in the shader and in
    // scissorForClip, matching the batch renderer's per-clip rounding.
    const QRect devRect(ix1, iy1, ix2 - ix1, iy2 - iy1);
    if (usesGlesRecords(m_rhi) && m_resolvedClipDeviceRects[i].isEmpty() != devRect.isEmpty())
        m_runClipsStale = true;
    m_resolvedClipDeviceRects[i] = devRect;

    // Map the snapped integer rect back to scene space through the
    // inverse projection; this is orientation- and dpr-agnostic (grab
    // layers render with a mirrored projection, for example). Pixel
    // centers never lie on the snapped boundaries, so the shader's
    // inclusion test is deterministic and matches the scissor exactly.
    const QPointF s0 = invProj.map(
            QPointF(devRect.x() / (deviceRect.width() * 0.5) - 1.0,
                    devRect.y() / (deviceRect.height() * 0.5) - 1.0));
    const QPointF s1 = invProj.map(
            QPointF((devRect.x() + devRect.width()) / (deviceRect.width() * 0.5) - 1.0,
                    (devRect.y() + devRect.height()) / (deviceRect.height() * 0.5) - 1.0));
    ResolvedClip &out = m_resolvedClips[i];
    out.rect[0] = float(qMin(s0.x(), s1.x()));
    out.rect[1] = float(qMin(s0.y(), s1.y()));
    out.rect[2] = float(qMax(s0.x(), s1.x()));
    out.rect[3] = float(qMax(s0.y(), s1.y()));
    memset(out.inv0, 0, sizeof(out.inv0));
    memset(out.inv1, 0, sizeof(out.inv1));
    memset(out.inv3, 0, sizeof(out.inv3));
    out.parentIndex = c.parentIndex;
    out.kind = 0;
    out.pad0 = out.pad1 = 0;
    if (oldKind != 0)
        m_runClipsStale = true;
    return true;
}

// Re-derives the scene-space AABB of every clip from the current root
// matrices, replicating the batch renderer's scissor computation (NDC-based
// with qRound to integer device pixels) bit-for-bit so boundary pixels agree.
// Returns false when a clip's transform no longer maps AABBs to AABBs, which
// invalidates the whole approach for that clip (handled by a full rebuild
// that reclassifies the subtree as unsupported).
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

// Re-resolves the clips whose matrix changed through state patches: clips
// patched directly, and (when rootsChanged) clips under roots the last sweep
// moved. Chains are walked rather than pre-intersected, so a clip's resolved
// form does not depend on its parent's and the rest stand.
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
        if (!moved)
            continue;
        if (!resolveClip(i, deviceRect, proj, invProj))
            return false;
        m_dirtyClips.add(quint32(i));
    }
    return true;
}

// Walks the scene in paint order, carrying the traversal context. The
// default QSGNodeUpdater only refreshes node state inside dirty subtrees, so
// the renderer computes state itself instead of relying on
// QSGBasicGeometryNode::matrix() / inheritedOpacity().
// Best-fit allocation from the freed-span list, splitting larger holes;
// appends fresh slots when nothing fits. Freed records need no clearing:
// only slots referenced by the order buffer are ever drawn.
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

// Returns a removed node's records to the free lists. Arena bytes and
// gradient stops stay allocated (both are append-only); their waste is
// counted and triggers a compacting full rebuild when excessive.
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
                        * (arenaIndexFormatFor(ref.family) == QRhiCommandBuffer::IndexUInt32
                           ? 4 : 2);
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

// Retargets every set entry carrying this logical texture to its new
// backing QRhiTexture (glyph atlas resize, layer resize). Slot bits and
// refcounts stand; only the SRBs need rebuilding.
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

bool Renderer::TextureSet::hasSamplerConflict(const QRhiTexture *texture,
                                              const QRhiSampler *sampler) const
{
    return texture && std::any_of(entries.cbegin(), entries.cend(), [texture, sampler](const TexRef &entry) {
        return entry.texture == texture && entry.sampler != sampler;
    });
}

// The scene walk assigns indices before buffer creation and uploads. Keep
// those indices stable across rebuilds and backing-store changes. QRhi
// versions a table if an overwritten descriptor is still in flight.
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
        // Use fresh slots in the allocated range, then recycle the oldest
        // hole. Texture churn alone should never enlarge a scene's range.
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

// Slot assignment for prims created by a structural walk: unlike the full
// rebuild's paint-order pass this searches every set (preferring one that
// already holds the texture, then slots released by freed spans) so reused
// textures do not duplicate entries.
void Renderer::assignIncrementalTextureSlot(quint32 p)
{
    if (m_shared->bindlessLayout) {
        assignBindlessTextureSlot(p);
        return;
    }
    const TexRef tex = m_primTex[p];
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
        // Same logical texture, new backing store: refresh in place.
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
                m_textureSets.push_back(TextureSet());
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

// Depth z for prims added by a structural walk: midpoints of the gap
// between their existing paint-order neighbors. Renormalizes every z (a
// full prim re-upload, but no reclassification) when an existing prim is
// out of order (a moved node) or a gap is exhausted.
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
                    // patchRootMatrix's forward sweep needs parents at lower
                    // slots; a reparent that breaks the invariant rebuilds.
                    m_structuralAbort = true;
                    return;
                }
                RootInfo &root = m_roots[slot];
                root.parentSlot = ctx.rootSlot;
                root.local = ctx.local * t->matrix();
                const QMatrix4x4 abs = m_roots[ctx.rootSlot].abs * root.local;
                ctx.rootScaleChanged = false;
                if (abs != root.abs) {
                    // The reused records below hold root-relative transforms
                    // that do not see this; the scale-derived parameters do.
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
                // Reused records move to the new root and see that as a
                // transform change.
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
        // Non-rectangular clips cannot be tested analytically by the fast
        // shaders; everything under them draws through the slow path, which
        // stencils the clip shapes.
        const bool forceSlow = ctx.clipIndex != ClipNone
                && m_clipChainHasNonRect[ctx.clipIndex];

        if (m_structuralWalk) {
            const auto it = m_nodeToPrim.find(gn);
            if (it != m_nodeToPrim.end() && !forceSlow && !m_dirtyPrimNodes.contains(gn)) {
                // Reuse: the records stand; only the inherited state (and
                // with it the pass membership and scale-derived parameters)
                // may have changed.
                PrimSpan &span = it.value();
                span.lastVisit = m_walkGeneration;
                NodeStateRecord &state = m_states[span.stateIndex];
                const bool rootChanged = state.rootIndex != ctx.rootSlot;
                const bool xformChanged = rootChanged
                        || memcmp(state.xform, ctx.local.constData(), 16 * sizeof(float)) != 0;
                // A different root can have any scale; under the same one
                // only a root-relative scale change matters.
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
        if (forceSlow || !buildPrimsForNode(gn, abs, rub, &built) || usesGlesOutlineMaterial(m_rhi, built)) {
            if (m_structuralWalk) {
                // Slow content appearing is a layout change only the full
                // walk expresses.
                m_structuralAbort = true;
                return;
            }
            // Fall back to drawing this node through its own material shader.
            if (!addSlowElement(gn, nullptr, ctx))
                ++m_skippedNodes;
            break;
        }
        if (built.isEmpty())
            break;

        NodeStateRecord state;
        memcpy(state.xform, ctx.local.constData(), 16 * sizeof(float));
        state.opacity = ctx.opacity;
        state.clipIndex = ctx.clipIndex;
        state.rootIndex = ctx.rootSlot;
        state.flags = 0;
        const quint32 stateIndex = allocateStateSlot();
        m_states[stateIndex] = state;
        m_dirtyStates.add(stateIndex);

        // Nodes with a history of prim-count changes (changing text) get
        // slack: degenerate copies of the last prim (zero rect, no fragments)
        // that in-place patches can grow into. Quad-only, alpha-only spans;
        // arena spans would need arena slack too.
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
            prim.z = -1.0f; // assigned by the paint-order z pass
            m_prims[p] = prim;
            m_primTex[p] = bp.tex;
            m_primSet[p] = AnySet;
            m_primIsOpaque[p] = bp.baseOpaque && ctx.opacity > 0.999f ? 1 : 0;
            m_primIsCore[p] = bp.promotedCore ? 1 : 0;
            m_primSlow[p] = SlowNone;
            m_dirtyPrims.add(p);

            ArenaRef ref;
            if (bp.arenaTopology != ArenaTopology::None) {
                ref.topology = bp.arenaTopology;
                ref.family = bp.arenaFamily;
                const quint32 stride = arenaStrideFor(bp.arenaFamily);
                // Pad so firstVertex lands exactly on a stride boundary; the
                // arena mixes vertex layouts of different strides.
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
                    const quint32 isize = arenaIndexFormatFor(bp.arenaFamily)
                                    == QRhiCommandBuffer::IndexUInt32 ? 4 : 2;
                    // Metal requires 4-byte-aligned index buffer offsets, so
                    // pad to 4 regardless of the index size.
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
            placeholder.extra[3] = 0.0f; // no gradient stop reference
            m_prims[p] = placeholder;
            m_primTex[p] = m_primTex[last];
            m_primSet[p] = AnySet;
            m_primIsOpaque[p] = 0;
            m_primIsCore[p] = 0;
            m_arenaRefs[p] = ArenaRef();
            m_primSlow[p] = SlowNone;
            m_dirtyPrims.add(p);
            if (m_structuralWalk && m_primTex[p].texture)
                assignIncrementalTextureSlot(p);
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

// Assigns paint-order z values, builds the order buffer (opaque
// front-to-back, then alpha back-to-front), assigns textures to texture-set
// slots and segments the order buffer into runs.
// Assigns the persistent per-prim properties that depend on paint order:
// the depth-buffer z and the texture set/slot. These live with the records
// (not the draw list) so order regeneration does not have to touch them;
// incremental structural updates will assign z by midpoint insertion and
// only renormalize when the strictly-decreasing walk finds violations.
void Renderer::assignZAndTextureSets()
{
    const quint32 paintCount = quint32(m_paintOrder.size());
    const float zRange = 1.0f / float(paintCount + 1);
    m_zRangeValue = zRange;
    for (quint32 k = 0; k < paintCount; ++k)
        m_prims[m_paintOrder[k]].z = 1.0f - float(k + 1) * zRange;

    // Slow elements and untextured primitives can join any set.
    m_primSet.assign(m_prims.size(), AnySet);
    if (m_shared->bindlessLayout) {
        if (m_textureSets.empty()) {
            m_textureSets.emplace_back().page = std::make_unique<BindlessPage>();
        } else {
            // Retain indices for surviving textures and free old slots before
            // deciding whether new textures need an overflow page.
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

    // The layout is identical for every texture set and does not change on
    // a scene rebuild. Keep the SRBs so resource updates can reuse their
    // native descriptor sets instead of consuming new pool allocations.
    for (TextureSet &set : m_textureSets) {
        set.entries.clear();
        set.refs.clear();
    }
    if (m_textureSets.empty())
        m_textureSets.push_back(TextureSet()); // set 0 exists even with no textures
    size_t setIndex = 0;
    // QRhi applies OpenGL sampler state to the texture object. Two slots
    // using that texture must agree on the sampler until the next set bind.
    const bool checkSamplerConflicts = m_rhi->backend() == QRhi::OpenGLES2;
    m_textureSetSrbsDirty = true;

    for (quint32 k = 0; k < paintCount; ++k) {
        const quint32 i = m_paintOrder[k];
        const TexRef &tex = m_primTex[i];
        if (!tex.texture)
            continue;
        TextureSet *set = &m_textureSets[setIndex];
        int found = -1;
        for (int s = 0; s < set->entries.size(); ++s) {
            if (set->entries[s] == tex) {
                found = s;
                break;
            }
        }
        if (found < 0) {
            if (set->entries.size() >= int(texSlotsPerSet)
                    || (checkSamplerConflicts && set->hasSamplerConflict(tex.texture, tex.sampler))) {
                if (++setIndex == m_textureSets.size())
                    m_textureSets.push_back(TextureSet());
                set = &m_textureSets[setIndex];
            }
            set->entries.append(tex);
            set->refs.append(0);
            found = set->entries.size() - 1;
        }
        ++set->refs[found];
        m_primSet[i] = quint32(setIndex);
        // Replace only the slot bits; bit 12 carries baseOpaque.
        m_prims[i].kindTex = (m_prims[i].kindTex & ~0xf00u) | (quint32(found) << 8);
    }
    for (size_t i = setIndex + 1; i < m_textureSets.size(); ++i)
        delete m_textureSets[i].srb;
    m_textureSets.resize(setIndex + 1);
}

// A render node without DepthAwareRendering may emit any z, or none, and
// may draw with or without depth testing. Opaque content drawn early in a
// depth-tested pass would then be overwritten by the node even when it is
// above it in paint order (or would depth-reject a node that tests against
// it), so the opaque pass has to go, as m_forceNoDepthBuffer does in the
// batch renderer. Only valid while m_slowElems is current, i.e. with no
// pending rebuild that would drop removed render nodes.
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
            // Quad, arena (family/topology) and slow transitions
            // end the run, as does a texture set switch; set-agnostic prims
            // ride along in whatever run is current. Fills and strokes share
            // one pipeline when unified, so they count as one family here
            // (the per-prim family in the ArenaRef stays exact).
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
            // A subpixel glyph selects dual-source blending for the whole alpha run.
            run.hasSubpixelText |= (m_prims[i].kindTex & 0xffu) == quint32(MaterialKind::SdfTextSubpixel);
            m_order.push_back(i);
            ++run.count;
        };

        if (opaquePass) {
            // Depth testing resolves the paint order for opaque content, so
            // prims regroup by draw family: interleaved quad/arena/slow
            // content would otherwise fragment into a run per transition.
            // Reverse paint order within each group keeps the front-to-back
            // early-z benefit.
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
            // Strict back-to-front: instances within a draw rasterize in
            // order, preserving the painter's algorithm without any overlap
            // analysis.
            // A promoted core only stands in for its fringe's interior
            // while opaque; under inherited opacity it would blend twice.
            // Without an opaque pass, opaque prims draw here too (blending
            // an opaque fragment is a no-op) and cores are dropped, the
            // fringe covering the full shape as under inherited opacity.
            // Nothing writes depth then, so the alpha pipelines' depth test
            // always passes against the cleared buffer.
            for (quint32 k = 0; k < paintCount; ++k) {
                const quint32 i = m_paintOrder[k];
                if ((m_noOpaquePass || !m_primIsOpaque[i]) && !m_primIsCore[i])
                    handlePrim(i);
            }
        }
        flushRun();
    };

    if (!m_noOpaquePass)
        addPrims(true);
    addPrims(false);
}

// Quads under axis-aligned clip chains are clamped to the clip rect in the
// vertex shader when their own transform maps AABBs to AABBs, so only runs
// holding other clipped content need the fragment clip test. Runs and order
// are unaffected, so a change in the inputs only needs this pass again.
void Renderer::classifyRunClips()
{
    const bool gles = usesGlesRecords(m_rhi);
    const bool deferQuads = !gles && canDeferQuadPipelines(m_rhi);
    const bool deferBuiltin = deferQuads && !m_noOpaquePass;
    bool simpleGlFill = deferBuiltin && desktopGlSimpleFillRequested(m_rhi) && !m_shared->bindlessLayout;
    unsigned required = 0;
    unsigned quadRequired = 0;
    unsigned subpixelRequired = 0;
    quint64 arenaRequired = 0;
    static_assert(ArenaFamilyCount * 8 <= 64);
    for (Run &run : m_runs) {
        run.hasClips = false;
        for (quint32 j = 0; j < run.count && !run.hasClips; ++j) {
            const quint32 i = m_order[run.base + j];
            // Not m_states[i]: slack placeholder records copy their source
            // prim's stateIndex and have no state slot of their own.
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
        if (gles && !run.slow && run.arenaTopology == ArenaTopology::None)
            required |= 1u << (2u * unsigned(!run.hasClips) + unsigned(!run.opaque));
        // Slow materials and stencil stamps have their own demand caches.
        if (deferBuiltin && !run.slow) {
            if (run.arenaTopology != ArenaTopology::None) {
                const unsigned index = unsigned(run.arenaFamily) * 8
                        + 4 * unsigned(run.arenaTopology != ArenaTopology::TriangleStrip)
                        + 2 * unsigned(run.opaque) + unsigned(!run.hasClips);
                arenaRequired |= quint64(1) << index;
            } else {
                const unsigned bit = 1u << (2u * unsigned(!run.hasClips) + unsigned(!run.opaque));
                (run.hasSubpixelText ? subpixelRequired : quadRequired) |= bit;
                if (simpleGlFill && !run.hasClips && !run.hasSubpixelText) {
                    const auto order = std::span(m_order).subspan(run.base, run.count);
                    simpleGlFill = std::ranges::all_of(order, [this](quint32 index) {
                        return supportsDesktopGlSimpleFill(m_prims[index]);
                    });
                }
            }
        }
    }
    if (deferBuiltin && !m_runs.empty()) {
        auto &state = deferredQuadPipelines[this];
        state.resolved &= state.eligible && state.required == quadRequired
                && state.subpixelRequired == subpixelRequired && state.arenaRequired == arenaRequired
                && state.simpleGlFill == simpleGlFill;
        state.eligible = true;
        state.simpleGlFill = simpleGlFill;
        state.required = quadRequired;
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
        records.requiredPipelines = required;
        bool single = true;
        records.sceneIsBasic = !records.basicProgramsFailed && std::all_of(m_order.cbegin(), m_order.cend(), [&](quint32 index) {
            const quint32 kindTex = m_prims[index].kindTex;
            const quint32 kind = kindTex & 0xffu;
            if (kind == std::to_underlying(MaterialKind::Texture)) {
                single &= (kindTex & 0xf00u) == 0;
                return true;
            }
            return kind == std::to_underlying(MaterialKind::FlatColor);
        });
        records.usesOnlyFirstSampler = records.sceneIsBasic && single;
        records.sceneIsCompact = !records.sceneIsBasic && !records.compactProgramsFailed
                && glesCompactRequested() && std::ranges::all_of(m_order, [this](quint32 index) {
            return supportsCompactGlesMaterial(m_prims[index].kindTex);
        });
        records.basicUsesScissor = records.sceneIsBasic && mapsAabbToAabb(projectionMatrixWithNativeNDC(0));
        if (records.basicUsesScissor) {
            for (const Run &run : m_runs) {
                if (!run.hasClips)
                    continue;
                const auto clipFor = [this](quint32 index) {
                    return m_states[m_prims[m_order[index]].stateIndex].clipIndex;
                };
                const quint32 clip = clipFor(run.base);
                int depth = 0;
                for (quint32 i = clip; i != ClipNone; i = m_resolvedClips[i].parentIndex) {
                    if (++depth > 32 || m_resolvedClips[i].kind != 0 || !m_clips[i].rectangular
                            || m_resolvedClipDeviceRects[i].isEmpty()) {
                        records.basicUsesScissor = false;
                        break;
                    }
                }
                for (quint32 j = 1; records.basicUsesScissor && j < run.count; ++j)
                    records.basicUsesScissor = clipFor(run.base + j) == clip;
                if (!records.basicUsesScissor)
                    break;
            }
        }
    }
    m_runClipsStale = false;
}

// Packs one indirect draw command per arena element, in paint order and
// contiguous per run, so an arena run becomes one multi-draw per span of
// same-indexedness elements instead of one draw call per element. The
// commands are static between draw-list changes: in-place patches must
// keep element shapes, so counts and offsets never move under them.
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
    for (SlowElement &e : m_slowElems)
        delete e.srb;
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
    m_roots.push_back(RootInfo()); // slot 0: implicit identity root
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

    assignZAndTextureSets();
    buildDrawList();
    buildArenaIndirectData();
    syncRootMatrixData();
    resolveClips(); // roots were just validated in pushClip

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

// Applies add/remove/blocked changes without reclassifying unchanged nodes:
// the same paint-order walk runs in reuse mode, keeping live spans (updating
// their state records when the inherited context changed), classifying only
// new or dirty nodes into free-listed slots, and freeing whatever it did not
// visit. Anything the walk cannot express falls back to a full rebuild.
void Renderer::structuralUpdateScene(QRhiResourceUpdateBatch *rub)
{
    // Slow elements interleave per-element UBO slices and SRBs that only
    // the full walk lays out; excessive waste needs the rebuild's
    // compaction.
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
            m_roots[it.value()].node = nullptr; // slot leaks until a rebuild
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
    m_clipsNeedResolveUpload = true; // clip indices were renumbered

    m_needsStructuralUpdate = false;
    m_drawListUploadPending = true;
    m_dirtyStateRoots.clear();
    m_dirtyPrimNodes.clear();
    qCDebug(lcGpuRenderer, "structural update: %d live spans, %d free spans, %d ordered prims",
            int(m_nodeToPrim.size()), int(m_freeSpans.size()), int(m_paintOrder.size()));
}

// Computes the state inherited from above the given node (exclusive): the
// nearest promoted root and the transform/opacity accumulated below it.
// Returns false when the node is not reachable from the root, i.e. it is in
// the middle of being removed.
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

    // Opacity accumulates over the whole chain; the transform restarts below
    // the nearest promoted root.
    qsizetype restartAfter = -1; // index in chain of the nearest promoted root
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

// Updates a promoted root's local matrix. The absolute matrices are
// re-derived once per frame by finishStatePatches(), however many roots
// moved.
void Renderer::patchRootMatrix(quint32 slot, const QMatrix4x4 &newLocal)
{
    m_roots[slot].local = newLocal;
    m_pendingRootPatches.push_back(slot);
}

// Updates the root-relative matrix of a clip whose ancestors moved below
// its root. Re-resolved by finishStatePatches().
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

// Completes the state patches of a frame. Re-derives the absolute matrices
// of the patched roots and their descendants in one forward sweep (parents
// always precede children in m_roots), re-prepares the slow elements below
// roots that moved, and re-resolves only the clips that moved, either with
// their root or through patchClip(). Translation alone, as in scrolling,
// leaves the records below the roots untouched; a scale change refreshes
// the scale-derived parameters beneath each affected root. Returns false
// when clip resolution requires a rebuild.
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
                m_rootChanged[s] = 0; // descendants stay put too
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

        // Slow elements bake the absolute transform into their uniforms.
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

// Drops the state patch bookkeeping when the frame falls back to a walk,
// which re-derives roots and clips from the tree.
void Renderer::discardStatePatches()
{
    m_pendingRootPatches.clear();
    if (m_anyClipPatched) {
        std::fill(m_clipPatched.begin(), m_clipPatched.end(), 0);
        m_anyClipPatched = false;
    }
}

// Refreshes the scale-derived parameters of the records anchored at the
// given root after its absolute scale changed. Nested promoted roots are
// left to their own entry in the patchRootMatrix sweep.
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
                QMatrix4x4 local;
                memcpy(local.data(), m_states[it.value().stateIndex].xform, 16 * sizeof(float));
                refreshScaleDependentPrims(gn, it.value(), local);
            }
        }
        refreshScaleDependentPrimsBelow(child, rootSlot);
    }
}

// Rewrites the NodeState records of the geometry nodes in this subtree after
// a transform or opacity change. Returns false when the change cannot be
// expressed as a state patch (unsupported clip context; opacity crossing the
// opaque threshold changes the paint-order lists; a node left out for its
// near-zero opacity becomes visible).
bool Renderer::patchStateSubtree(QSGNode *node, const QMatrix4x4 &local, float opacity)
{
    if (node->isSubtreeBlocked())
        return true; // was blocked when built too, nothing recorded beneath

    const QMatrix4x4 *childLocal = &local;
    QMatrix4x4 combined;

    switch (node->type()) {
    case QSGNode::TransformNodeType: {
        QSGTransformNode *t = static_cast<QSGTransformNode *>(node);
        const auto it = m_nodeToRootSlot.constFind(t);
        if (it != m_nodeToRootSlot.constEnd()) {
            // The subtree below the promoted root stores root-relative state
            // that is unaffected by this change; only the root moves. Still
            // descend for opacity, with the transform restarting at identity.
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
        // The clip rect is stored relative to its root, under the same
        // matrix as the clip node's children (clip nodes have no transform
        // of their own); only clips the last walk recorded can be patched.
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
                if (quint8(baseOpaque && opacity > 0.999f) != m_primIsOpaque[p])
                    return false; // opaque/alpha list membership changed
            }
            // Slow elements re-derive their uniforms from the state record.
            if (m_primSlow[span.firstPrim] != SlowNone)
                m_slowElems[m_primSlow[span.firstPrim]].needsPrepare = true;
            NodeStateRecord &state = m_states[span.stateIndex];
            if (state.clipIndex != ClipNone
                    && mapsAabbToAabb(state.xform) != mapsAabbToAabb(local)) {
                m_runClipsStale = true;
            }
            // Root moves are refreshed by finishStatePatches(); here only
            // the root-relative scale can change (not with translation,
            // rotation or opacity).
            const bool scaleChanged = stateChangeAffectsScale(
                    m_prims[span.firstPrim].kindTex & 0xffu, state.xform, local);
            memcpy(state.xform, local.constData(), 16 * sizeof(float));
            state.opacity = opacity;
            m_dirtyStates.add(span.stateIndex);
            if (scaleChanged)
                refreshScaleDependentPrims(gn, span, local);
        } else if (opacity >= 0.001f && m_opacityCulledNodes.contains(gn)) {
            return false; // becomes visible; only a walk can add its records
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

// Re-runs quad extraction for a node whose geometry/material changed in
// place. Returns false when the node's drawability, prim count, textures or
// opaqueness changed (those need the full rebuild).
bool Renderer::patchGeometryNode(QSGGeometryNode *gn, QRhiResourceUpdateBatch *rub)
{
    const auto it = m_nodeToPrim.constFind(gn);
    if (it == m_nodeToPrim.constEnd()) {
        // The walk omits blocked subtrees. Unblocking triggers a structural
        // update that picks up their latest geometry and material.
        return nodeUpdater()->isNodeBlocked(gn, rootNode());
    }

    const PrimSpan span = it.value();
    const NodeStateRecord &state = m_states[span.stateIndex];
    const quint32 first = span.firstPrim;
    const bool gles = usesGlesOrderBuffer(m_orderBuf);
    if (gles && span.primCount == 1
            && (m_prims[first].kindTex & 0xffu) == quint32(MaterialKind::FlatColor)
            && !m_primIsCore[first] && m_primSlow[first] == SlowNone
            && m_arenaRefs[first].topology == ArenaTopology::None) {
        quint32 color = 0;
        if (readPlainRectColor(*gn, m_prims[first], &color)
                && quint8((color >> 24) == 255 && state.opacity > 0.999f) == m_primIsOpaque[first]) {
            if (m_prims[first].color != color) {
                m_prims[first].color = color;
                m_dirtyPrims.add(first);
            }
            return true;
        }
    }

    // Slow elements: overwrite the geometry bytes in place when they fit and
    // schedule a uniform/texture/pipeline refresh.
    if (m_primSlow[span.firstPrim] != SlowNone) {
        SlowElement &e = m_slowElems[m_primSlow[span.firstPrim]];
        if (!e.node)
            return false;
        const QSGGeometry *g = e.node->geometry();
        QRhiGraphicsPipeline::Topology topology;
        if (!slowTopology(g->drawingMode(), &topology))
            return false;
        if (slowShaderFor(e.node->activeMaterial()) != e.shader)
            return false; // material type changed
        const quint32 vbytes = quint32(g->vertexCount()) * quint32(g->sizeOfVertex());
        const quint32 ibytes = quint32(g->indexCount())
                * (g->indexType() == QSGGeometry::UnsignedIntType ? 4 : 2);
        if (vbytes > e.vbCapacity || ibytes > e.ibCapacity)
            return false;
        if (vbytes > 0) {
            memcpy(m_slowVertexData.data() + e.vbOffset,
                   const_cast<QSGGeometry *>(g)->vertexData(), vbytes);
            m_dirtySlowVerts.add(e.vbOffset, e.vbOffset + vbytes - 1);
        }
        e.vertexCount = quint32(g->vertexCount());
        e.indexCount = quint32(g->indexCount());
        if (ibytes > 0) {
            memcpy(m_slowIndexData.data() + e.ibOffset,
                   const_cast<QSGGeometry *>(g)->indexData(), ibytes);
            m_dirtySlowIndices.add(e.ibOffset, e.ibOffset + ibytes - 1);
        }
        e.needsPrepare = true;
        return true;
    }

    // Recompute the absolute transform (needed for SDF parameters). The
    // stored floats are column-major, matching QMatrix4x4's internal layout.
    QMatrix4x4 localFromState;
    memcpy(localFromState.data(), state.xform, 16 * sizeof(float));
    const QMatrix4x4 abs = m_roots[state.rootIndex].abs * localFromState;

    // The builder appends the gradient stops of every record it produces.
    // A patch that keeps the stop count rewrites the record's existing stops
    // in place instead (most patches change geometry, not stops) and drops
    // the appended copy; failed patches leave the copy as waste for the
    // compaction check, the walk reclassifying the node appends anew.
    const size_t gradientMark = m_gradientStopData.size();
    const DirtyRange gradientDirtyBefore = m_dirtyGradientWords;
    auto gradientWasteOnFailure = qScopeGuard([this, gradientMark] {
        m_gradientWasteWords += m_gradientStopData.size() - gradientMark;
    });

    QVarLengthArray<BuiltPrim, 16> built;
    if (!buildPrimsForNode(gn, abs, rub, &built) || usesGlesOutlineMaterial(m_rhi, built))
        return false;
    const quint32 capacity = qMax(span.capacity, span.primCount);
    if (quint32(built.size()) != span.primCount
            && quint32(built.size()) > capacity) {
        // Count changes for this node exceed its slack (or it has none yet):
        // remember it so the upcoming rebuild allocates slack, making
        // subsequent count changes cheap in-place patches.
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
            return false; // changing blend pipelines requires rebuilding the runs
        if (!(bp.tex == m_primTex[p]) || bp.tex.source != m_primTex[p].source) {
            if (bp.tex.source && bp.tex.source == m_primTex[p].source
                    && bp.tex.sampler == m_primTex[p].sampler) {
                // Same logical texture with a new backing store (glyph atlas
                // or layer resize): retarget the set entries; the slot bits
                // and refcounts stand.
                retargetTextureEntries(bp.tex.source, bp.tex.texture);
                m_primTex[p] = bp.tex;
            } else {
                qCDebug(lcGpuRenderer, "patch fail %p: texture %p -> %p", (void *) gn,
                        (void *) m_primTex[p].texture, (void *) bp.tex.texture);
                return false; // texture change invalidates set/slot assignment
            }
        }
        if (quint8(bp.baseOpaque && state.opacity > 0.999f) != m_primIsOpaque[p])
            return false;
        const ArenaRef &ref = m_arenaRefs[p];
        if (bp.arenaTopology != ref.topology
                || bp.arenaVertexCount != ref.vertexCount
                || bp.arenaIndexCount != ref.indexCount) {
            return false; // arena allocation changed shape
        }

        if (bp.arenaTopology != ArenaTopology::None) {
            if (bp.arenaFamily != ref.family)
                return false;
            // Overwrite the arena bytes in place.
            const quint32 stride = arenaStrideFor(ref.family);
            const size_t vbytes = size_t(bp.arenaVertexCount) * stride;
            const size_t vOfs = size_t(ref.firstVertex) * stride;
            memcpy(m_arenaVertexData.data() + vOfs, bp.arenaVertexData, vbytes);
            if (vbytes > 0)
                m_dirtyArenaVerts.add(quint32(vOfs), quint32(vOfs + vbytes - 1));
            if (bp.arenaIndexCount > 0) {
                const quint32 isize = arenaIndexFormatFor(ref.family)
                                == QRhiCommandBuffer::IndexUInt32 ? 4 : 2;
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

        const quint32 slotAndOpaqueBits = prim.kindTex & ~0xffu;
        const float z = prim.z;
        if (gles && (prim.kindTex & 0xffu) != (updated.kindTex & 0xffu))
            m_runClipsStale = true;
        prim = updated;
        prim.stateIndex = span.stateIndex;
        prim.kindTex = (prim.kindTex & 0xffu) | slotAndOpaqueBits;
        prim.z = z;
        m_dirtyPrims.add(p);
    }

    // Shrank within slack: degenerate the now-unused records (zero rect
    // draws no fragments; texture/slot bits stay valid for future growth).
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
        // Every record kept its old stops: the appended copy goes.
        m_gradientStopData.resize(gradientMark);
        m_dirtyGradientWords = gradientDirtyBefore;
    }
    gradientInPlace.forEachRange([this](quint32 first, quint32 last) {
        m_dirtyGradientWords.add(first, last);
    });
    return true;
}

// A transform animating a single flat quad only needs to write its matrix.
bool Renderer::patchFlatQuadTransform(QSGTransformNode *transform, const QMatrix4x4 &parentMatrix,
                                      float opacity)
{
    QSGGeometryNode *leaf = soleGeometryLeaf(transform);
    if (!leaf)
        return false;

    // Read the current span: geometry patches can change its material kind
    // in place, and a structural walk can recycle its state slot.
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
    // Patch failures fall back to the structural walk: it reclassifies the
    // failing nodes (still marked dirty) and re-compares every state record,
    // covering the unprocessed remainder of both dirty sets.
    for (QSGGeometryNode *gn : std::as_const(m_dirtyPrimNodes)) {
        if (!patchGeometryNode(gn, rub)) {
            qCDebug(lcGpuRenderer, "in-loop structural update: geometry patch failed for %p mat %p",
                    (void *) gn, (void *) gn->activeMaterial()->type());
            structuralUpdateScene(rub);
            return;
        }
    }

    // Siblings dirtied in the same frame (every delegate of an animated
    // Repeater, say) share their parent's inherited state; memoizing it
    // turns N ancestor-chain walks into one. Nothing the walk reads
    // changes inside this loop, so the memo stays valid throughout.
    // Notification order keeps siblings adjacent, so the last parent's state
    // is kept at hand; others are only hashed when parents interleave.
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
            continue; // detached; a structural change will follow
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

    m_dirtyStateRoots.clear();
    m_dirtyPrimNodes.clear();
}

// Grows-only buffer management; a growth invalidates previous contents so
// callers must schedule a full upload afterwards.
static bool ensureBufferCapacity(QRhi *rhi, QRhiBuffer *&buf, QRhiBuffer::Type type,
                                 QRhiBuffer::UsageFlags usage, quint32 neededSize, bool &changed)
{
    const quint32 currentSize = buf ? buf->size() : 0;
    if (currentSize && currentSize >= neededSize)
        return true;

    quint64 newSize = qMax(currentSize, 256u);
    while (newSize < neededSize)
        newSize += newSize / 2 + 64;
    // A runtime storage buffer binding spans the whole allocation and its
    // range must be a multiple of four bytes.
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
        // Keep the binding's resource identity, but force the next call to retry.
        buf->setSize(0);
        qCWarning(lcGpuRenderer, "Failed to create GPU renderer buffer of %u bytes", size);
        return false;
    }
    changed = true;
    return true;
}

// Only the active culling scene is exposed to compute. A shared writable
// table containing other layers' outputs would introduce false dependencies.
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
    const bool gles = usesGlesRecords(m_rhi);
    // Decide up front whether culling engages so its buffers, SRBs and
    // pipelines are only created when a scene actually crosses the
    // threshold; small scenes and typical layers never pay for them.
    // Quad prim counts only change with a rebuild or structural update, so
    // flips happen on frames that upload the whole order buffer and can
    // swap the SRBs' order-buffer binding safely.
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
            m_textureSetSrbsDirty = true; // binding 4 swaps order buffers
        }
        if (!m_cullActive) {
            m_hasCullableRuns = false;
            m_cullChunkCount = 0;
        }
    }

    const quint32 primBytes = quint32(m_prims.size() * sizeof(PrimRecord));
    const quint32 stateBytes = quint32(m_states.size() * sizeof(NodeStateRecord));
    const quint32 orderBytes = quint32(m_order.size() * sizeof(quint32));
    // The bindless shader reads four packed order indices per uvec4.
    const quint32 orderBufferBytes = m_shared->bindlessLayout ? ((orderBytes + 15u) & ~15u) : orderBytes;
    const quint32 clipBytes = quint32(m_resolvedClips.size() * sizeof(ResolvedClip));
    const quint32 rootBytes = quint32(m_roots.size() * 16 * sizeof(float));

    // No scene-buffer uploads are queued until all allocations succeed.
    auto resetOnFailure = qScopeGuard([this] { releaseCachedResources(); });
    bool srbInvalid = false;
    const auto ensureStorage = [&](QRhiBuffer *&buf, quint32 size) {
        return ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static,
                                    QRhiBuffer::StorageBuffer, size, srbInvalid);
    };
    if (!ensureStorage(m_primBuf, primBytes)
            || !ensureStorage(m_stateBuf, stateBytes)
            || !ensureBufferCapacity(m_rhi, m_orderBuf, QRhiBuffer::Static,
                                     gles ? QRhiBuffer::VertexBuffer : QRhiBuffer::StorageBuffer,
                                     orderBufferBytes, srbInvalid)
            || !ensureStorage(m_gradientBuf, quint32(qMax<size_t>(2, m_gradientStopData.size())) * 4)) {
        return false;
    }
    GlesVertexRecords *records = nullptr;
    if (gles) {
        records = &glesRecords[this];
        if (!ensureRecordTexture(m_rhi, records->prims, m_prims.size(), sizeof(PrimRecord), srbInvalid)
                || !ensureRecordTexture(m_rhi, records->states, m_states.size(), sizeof(NodeStateRecord), srbInvalid)
                || !ensureRecordTexture(m_rhi, records->roots, m_roots.size(), 16 * sizeof(float), srbInvalid)) {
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
        // Worst case one chunk per run plus one per 256 order slots.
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
    if (!ensureStorage(m_clipBuf, clipBytes)
            || (!gles && !ensureStorage(m_rootBuf, rootBytes))
            || !ensureBufferCapacity(m_rhi, m_viewUbuf,
                                     m_shared->bindlessLayout ? QRhiBuffer::Static : QRhiBuffer::Dynamic,
                                     QRhiBuffer::UniformBuffer, 80, srbInvalid)) {
        return false;
    }
    // Plain vertex/index inputs do not need placeholder buffers for empty arenas.
    const auto ensureDrawBuffer = [&](QRhiBuffer *&buf, QRhiBuffer::UsageFlag usage, size_t size) {
        return size == 0 || ensureBufferCapacity(m_rhi, buf, QRhiBuffer::Static, usage,
                                                 quint32(size), m_fullUploadPending);
    };
    const size_t slowVertexBytes = qMax(m_slowVertexData.size(), m_slowElems.empty() ? size_t{0} : size_t{1});
    bool instanceBufferChanged = false;
    if (!ensureDrawBuffer(m_arenaIndirectBuf, QRhiBuffer::IndirectBuffer, m_arenaIndirectData.size())
            || !ensureDrawBuffer(m_arenaVbuf, QRhiBuffer::VertexBuffer, m_arenaVertexData.size())
            || !ensureDrawBuffer(m_arenaIbuf, QRhiBuffer::IndexBuffer, m_arenaIndexData.size())
            || !ensureDrawBuffer(m_slowVbuf, QRhiBuffer::VertexBuffer, slowVertexBytes)
            || !ensureDrawBuffer(m_slowIbuf, QRhiBuffer::IndexBuffer, m_slowIndexData.size())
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
    m_fullUploadPending |= srbInvalid;

    if (newDummyTexture) {
        const quint32 white = 0xffffffffu;
        QRhiTextureUploadDescription desc(
                QRhiTextureUploadEntry(0, 0, QRhiTextureSubresourceUploadDescription(&white, 4)));
        rub->uploadTexture(newDummyTexture.get(), desc);
        m_shared->dummyTexture = newDummyTexture.release();
    }

    // Any pending glyph cache texture updates accumulated during preprocess.
    if (QRhiResourceUpdateBatch *glyphBatch = m_context->maybeGlyphCacheResourceUpdates()) {
        rub->merge(glyphBatch);
        m_context->resetGlyphCacheResources();
    }

    if (m_fullUploadPending) {
        if (!m_gradientStopData.empty()) {
            rub->uploadStaticBuffer(m_gradientBuf, 0,
                                    quint32(m_gradientStopData.size()) * 4,
                                    m_gradientStopData.data());
        }
    } else if (!m_gradientStopData.empty()) {
        // Stops a patch appended and then dropped again can leave ranges
        // reaching past the end.
        m_dirtyGradientWords.forEachRange([&](quint32 first, quint32 last) {
            rub->uploadStaticBuffer(m_gradientBuf, first * 4, (last - first + 1) * 4,
                                    m_gradientStopData.data() + first);
        }, quint32(m_gradientStopData.size()) - 1);
    }
    m_dirtyGradientWords.reset();

    const bool uploadDrawList = m_fullUploadPending || m_drawListUploadPending;
    m_arenaIcbsStale |= uploadDrawList;
    if (records) {
        uploadRecordChanges(rub, records->prims.get(), m_primBuf, std::as_bytes(std::span(m_prims)), sizeof(PrimRecord),
                            m_dirtyPrims, m_fullUploadPending);
        uploadRecordChanges(rub, records->states.get(), m_stateBuf, std::as_bytes(std::span(m_states)), sizeof(NodeStateRecord),
                            m_dirtyStates, m_fullUploadPending);
        uploadRecordChanges(rub, records->roots.get(), nullptr, std::as_bytes(std::span(m_rootMatrixData)),
                            16 * sizeof(float), m_dirtyRoots, m_fullUploadPending);
    }
    if (m_fullUploadPending) {
        if (!records) {
            rub->uploadStaticBuffer(m_primBuf, 0, primBytes, m_prims.data());
            rub->uploadStaticBuffer(m_stateBuf, 0, stateBytes, m_states.data());
        }
        rub->uploadStaticBuffer(m_orderBuf, 0, orderBytes, m_order.data());
        rub->uploadStaticBuffer(m_clipBuf, 0, clipBytes, m_resolvedClips.data());
        if (!gles)
            rub->uploadStaticBuffer(m_rootBuf, 0, rootBytes, m_rootMatrixData.data());
        if (!m_arenaVertexData.empty()) {
            rub->uploadStaticBuffer(m_arenaVbuf, 0, quint32(m_arenaVertexData.size()),
                                    m_arenaVertexData.data());
        }
        if (!m_arenaIndexData.empty()) {
            rub->uploadStaticBuffer(m_arenaIbuf, 0, quint32(m_arenaIndexData.size()),
                                    m_arenaIndexData.data());
        }
        if (!m_slowVertexData.empty()) {
            rub->uploadStaticBuffer(m_slowVbuf, 0, quint32(m_slowVertexData.size()),
                                    m_slowVertexData.data());
        }
        if (!m_slowIndexData.empty()) {
            rub->uploadStaticBuffer(m_slowIbuf, 0, quint32(m_slowIndexData.size()),
                                    m_slowIndexData.data());
        }

        m_fullUploadPending = false;
        m_clipsNeedResolveUpload = false;
    } else {
        if (m_drawListUploadPending && orderBytes > 0)
            rub->uploadStaticBuffer(m_orderBuf, 0, orderBytes, m_order.data());
        // One upload per dirty range: element offset and count scaled by the
        // element size (1 for the byte-granular arenas).
        const auto uploadRanges = [rub](DirtyRange &ranges, QRhiBuffer *buf, quint32 elementSize,
                                        const void *data, size_t elementCount) {
            if (!ranges.isValid() || elementCount == 0)
                return;
            ranges.forEachRange([&](quint32 first, quint32 last) {
                rub->uploadStaticBuffer(buf, first * elementSize, (last - first + 1) * elementSize,
                                        static_cast<const char *>(data) + size_t(first) * elementSize);
            }, quint32(elementCount - 1));
        };
        if (!records) {
            uploadRanges(m_dirtyPrims, m_primBuf, sizeof(PrimRecord), m_prims.data(), m_prims.size());
            uploadRanges(m_dirtyStates, m_stateBuf, sizeof(NodeStateRecord), m_states.data(), m_states.size());
        }
        if (!gles)
            uploadRanges(m_dirtyRoots, m_rootBuf, 16 * sizeof(float), m_rootMatrixData.data(),
                         m_rootMatrixData.size() / 16);
        if (m_clipsNeedResolveUpload && clipBytes > 0) {
            rub->uploadStaticBuffer(m_clipBuf, 0, clipBytes, m_resolvedClips.data());
            m_clipsNeedResolveUpload = false;
        } else {
            uploadRanges(m_dirtyClips, m_clipBuf, sizeof(ResolvedClip), m_resolvedClips.data(),
                         m_resolvedClips.size());
        }
        uploadRanges(m_dirtyArenaVerts, m_arenaVbuf, 1, m_arenaVertexData.data(),
                     m_arenaVertexData.size());
        uploadRanges(m_dirtyArenaIndices, m_arenaIbuf, 1, m_arenaIndexData.data(),
                     m_arenaIndexData.size());
        uploadRanges(m_dirtySlowVerts, m_slowVbuf, 1, m_slowVertexData.data(),
                     m_slowVertexData.size());
        uploadRanges(m_dirtySlowIndices, m_slowIbuf, 1, m_slowIndexData.data(),
                     m_slowIndexData.size());
    }
    m_drawListUploadPending = false;

    if (uploadDrawList) {
        if (!m_arenaIndirectData.empty()) {
            rub->uploadStaticBuffer(m_arenaIndirectBuf, 0,
                                    quint32(m_arenaIndirectData.size()),
                                    m_arenaIndirectData.data());
        }
        if (m_cullEnabled && m_cullActive) {
            // Run table for the culling passes: base, count, chunk count
            // (0 for runs that are not culled), first global chunk index.
            // Only quad fast runs are culled; slow and arena draws read the
            // CPU-side order and are untouched by the compute passes.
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

    // The projection can change on resize without any node being dirtied;
    // 80 bytes per frame is noise. pixelSize feeds the smooth-AA extrusion.
    struct {
        float projection[16];
        float pixelSize[2];
        float pad[2];
    } viewData;
    memcpy(viewData.projection, projectionMatrix(0).constData(), 16 * sizeof(float));
    const QRect vpr = viewportRect();
    viewData.pixelSize[0] = vpr.width() > 0 ? 2.0f / float(vpr.width()) : 0.0f;
    viewData.pixelSize[1] = vpr.height() > 0 ? 2.0f / float(vpr.height()) : 0.0f;
    viewData.pad[0] = viewData.pad[1] = 0.0f;
    // The projection only changes on resize; skipping the no-op update
    // matters for layer-heavy scenes, where every layer's renderer would
    // otherwise pay a per-pass dynamic-buffer update (buffer growth resets
    // the cache since a new buffer starts undefined).
    static_assert(sizeof(viewData) == sizeof(m_viewDataCache));
    const bool viewChanged = srbInvalid || !m_viewDataCacheValid
            || memcmp(&viewData, m_viewDataCache, sizeof(viewData)) != 0;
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

    // The culling SRBs must exist before the texture-set SRBs pick which
    // order buffer to bind, so a creation failure can fall back cleanly.
    m_tileSrbDirty |= srbInvalid;

    if (m_cullEnabled && m_cullActive && !m_shared->cullTable && (srbInvalid || !m_cullFlagsSrb)) {
        if (!m_cullFlagsSrb) {
            m_cullFlagsSrb = m_rhi->newShaderResourceBindings();
            m_cullScanSrb = m_rhi->newShaderResourceBindings();
            m_cullScatterSrb = m_rhi->newShaderResourceBindings();
        }
        const auto stage = QRhiShaderResourceBinding::ComputeStage;
        // Scratch and chunk totals are written and read in the same compute pass.
        // All three SRBs must agree on the access for each shared buffer.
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
            delete m_cullFlagsSrb;
            m_cullFlagsSrb = nullptr;
            delete m_cullScanSrb;
            m_cullScanSrb = nullptr;
            delete m_cullScatterSrb;
            m_cullScatterSrb = nullptr;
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

    // A sampled render target may be another layer's color attachment. QRhi
    // tracks the entire texture array at bind time, including unused indices.
    const Renderer *owner = std::any_of(set.entries.cbegin(), set.entries.cend(), [](const TexRef &entry) {
        return entry.texture && entry.texture->flags().testFlag(QRhiTexture::RenderTarget);
    }) ? this : nullptr;
    const int count = set.entries.size();
    const int previousWidth = page.textureRange.width();
    if (page.table && (page.table->exclusiveOwner != owner || previousWidth < count))
        releaseTextureSet(set);
    const bool assigned = !page.table;
    if (assigned) {
        // Reserve only what a new scene needs. Leave room for further growth
        // when an existing scene outgrows its range.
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
        // Descriptor order matches sceneData() in scenebuffers.glsl.
        if (!updateSceneBuffers(set.srb, page.sceneIndex, m_viewUbuf, {{
                { m_primBuf }, { m_stateBuf },
                { m_cullEnabled && m_cullActive ? m_culledOrderBuf : m_orderBuf },
                { m_clipBuf }, { m_rootBuf }, { m_gradientBuf }
        }})) {
            releaseTextureSet(set);
            return false;
        }
    }
    // A new range can be uploaded in order without building a dirty-slot set.
    // Keep it dirty if a descriptor update fails before the upload completes.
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
    if (needsCreate)
        set.srb = m_rhi->newShaderResourceBindings();

    QVarLengthArray<QRhiShaderResourceBinding::TextureAndSampler, 8> texSamplers;
    QRhiSampler *dummySampler = m_shared->samplers.isEmpty()
            ? nullptr : m_shared->samplers.constBegin().value();
    if (!dummySampler) {
        QRhiSampler *s = m_rhi->newSampler(QRhiSampler::Nearest, QRhiSampler::Nearest,
                                           QRhiSampler::None, QRhiSampler::ClampToEdge,
                                           QRhiSampler::ClampToEdge);
        s->create();
        m_shared->samplers.insert(0, s);
        dummySampler = s;
    }
    for (quint32 i = 0; i < shaderTextureCount; ++i) {
        // Entries released by freed spans are null until reused.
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
        const auto both = Binding::VertexStage | Binding::FragmentStage;
        set.srb->setBindings({
        Binding::uniformBuffer(0, Binding::VertexStage, m_viewUbuf),
        Binding::bufferLoad(2, both, m_primBuf),
        Binding::bufferLoad(3, both, m_stateBuf),
        Binding::bufferLoad(4, Binding::VertexStage,
                            m_cullEnabled && m_cullActive ? m_culledOrderBuf : m_orderBuf),
        Binding::bufferLoad(5, m_vertexClipping ? both : Binding::FragmentStage, m_clipBuf),
        Binding::bufferLoad(6, Binding::VertexStage, m_rootBuf),
        Binding::sampledTextures(7, Binding::FragmentStage, shaderTextureCount, texSamplers.constData()),
        Binding::bufferLoad(gradientBufferBinding, Binding::FragmentStage, m_gradientBuf)
        });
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
    // The culling compute pipelines do not depend on the render pass
    // descriptor, so they live outside the recreation check below. They are
    // shared: compute pipelines only need a layout-compatible SRB, and all
    // renderers build identical culling SRB layouts.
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
            delete m_shared->cullFlagsPipeline;
            m_shared->cullFlagsPipeline = nullptr;
            delete m_shared->cullScanPipeline;
            m_shared->cullScanPipeline = nullptr;
            delete m_shared->cullScatterPipeline;
            m_shared->cullScatterPipeline = nullptr;
            m_cullEnabled = false;
            m_textureSetSrbsDirty = true; // rebind the CPU-side order buffer
        }
    }

    const QSGRenderTarget &rt(renderTarget());
    const int sampleCount = rt.rt->sampleCount();
    if (m_sharedGeneration != m_shared->generation) {
        // The shared caches were cleared; drop the non-owning pointers.
        m_opaquePipeline = nullptr;
        m_alphaPipeline = nullptr;
        memset(m_arenaPipelines, 0, sizeof(m_arenaPipelines));
        m_pipelineRpDesc = nullptr;
        m_sharedGeneration = m_shared->generation;
    }
    const bool sameTarget = m_pipelineRpDesc == rt.rpDesc && m_pipelineSampleCount == sampleCount;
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
        bool deferTextureBackend = m_rhi->backend() == QRhi::Vulkan;
#ifdef Q_OS_WIN
        deferTextureBackend = deferTextureBackend || m_rhi->backend() == QRhi::OpenGLES2;
#endif
        const auto targetType = rt.rt->resourceType();
        const bool deferForTarget = targetType == QRhiResource::SwapChainRenderTarget
                || (deferTextureBackend && texturePipelineDeferralRequested()
                    && targetType == QRhiResource::TextureRenderTarget);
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
                        slot = builder.quad(i % 2 == 0, i >= 2, false,
                                            startup->simpleGlFill && !(subpixelFallback & bit));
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
        const bool scissor = records.basicUsesScissor;
        const bool compact = records.sceneIsCompact;
        if (!sameTarget) {
            records.pipelines = {};
            records.compactPipelines = {};
            records.basicPipelines = {};
            records.singleSamplerPipelines = {};
            records.scissorPipelines = {};
            records.singleSamplerScissorPipelines = {};
        }
        auto &active = records.activePipelines();
        unsigned missing = compact ? (records.requiredPipelines | records.requiredPipelines >> 2) & 3u
                                   : records.requiredPipelines;
        for (size_t i = 0; i < active.size(); ++i) {
            if (active[i])
                missing &= ~(1u << i);
        }
        if (missing) {
            const auto retryWithoutCompact = [&] {
                records.compactProgramsFailed = true;
                records.sceneIsCompact = false;
                return ensurePipelines();
            };
            const QShader vertex = loadGlesShader(compact ? GlesShader::CompactVertex
                    : basic ? GlesShader::BasicVertex : GlesShader::Vertex);
            if (!vertex.isValid())
                return compact && retryWithoutCompact();
            const bool redSdf = m_rhi->isFeatureSupported(QRhi::RedOrAlpha8IsRed);
            const QShader compactFragment = compact
                    ? loadGlesShader(redSdf ? GlesShader::Compact : GlesShader::CompactAlpha) : QShader();
            if (compact && !compactFragment.isValid())
                return retryWithoutCompact();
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
            QRhiVertexInputLayout layout;
            layout.setBindings({{sizeof(quint32), QRhiVertexInputBinding::PerInstance}});
            layout.setAttributes({{0, 0, QRhiVertexInputAttribute::UInt, 0}});
            for (size_t i = 0; i < active.size(); ++i) {
                if (!(missing & (1u << i)))
                    continue;
                const QShader fragment = compact ? compactFragment : fragmentShader(i < 2 && !scissor);
                if (!fragment.isValid())
                    return false;
                const bool alpha = i % 2;
                auto pipeline = std::unique_ptr<QRhiGraphicsPipeline>(m_rhi->newGraphicsPipeline());
                pipeline->setTopology(QRhiGraphicsPipeline::TriangleStrip);
                pipeline->setSampleCount(sampleCount);
                pipeline->setDepthTest(true);
                pipeline->setDepthWrite(!alpha);
                pipeline->setDepthOp(QRhiGraphicsPipeline::LessOrEqual);
                if (scissor && i < 2)
                    pipeline->setFlags(QRhiGraphicsPipeline::UsesScissor);
                if (alpha) {
                    QRhiGraphicsPipeline::TargetBlend blend;
                    blend.enable = true;
                    pipeline->setTargetBlends({blend});
                }
                pipeline->setVertexInputLayout(layout);
                pipeline->setShaderStages({{QRhiShaderStage::Vertex, vertex},
                                           {QRhiShaderStage::Fragment, fragment}});
                pipeline->setShaderResourceBindings(m_srb);
                pipeline->setRenderPassDescriptor(rt.rpDesc);
                if (!pipeline->create()) {
                    if (compact)
                        return retryWithoutCompact();
                    if (!basic)
                        return false;
                    records.basicProgramsFailed = true;
                    records.sceneIsBasic = records.usesOnlyFirstSampler = records.basicUsesScissor = false;
                    return ensurePipelines();
                }
                active[i] = std::move(pipeline);
                qCDebug(lcGpuRenderer, "created GLES pipeline slot %zu (compact=%d basic=%d scissor=%d)",
                        i, compact, basic, scissor);
            }
        }
        m_opaquePipeline = active[0].get();
        m_alphaPipeline = active[1].get();
        m_opaqueNoClipPipeline = active[compact ? 0 : 2].get();
        m_alphaNoClipPipeline = active[compact ? 1 : 3].get();
        m_subpixelPipelinesResolved = true;
    } else if (!ensureBuiltinMaterialPipelines(rt, sampleCount)) {
        return false;
    }

    m_pipelineRpDesc = rt.rpDesc;
    m_pipelineSampleCount = sampleCount;
    return true;
}

// Everything that must happen before any pass begins: scene updates,
// buffer/SRB/pipeline maintenance and uploads into the frame's resource
// update batch. Sets m_sceneReady for the recording stages.
bool Renderer::prepareFrame(QRhiResourceUpdateBatch *rub)
{
    QElapsedTimer timer;
    const bool logFrames = lcGpuRenderer().isDebugEnabled();
    if (logFrames)
        timer.start();

    // flags() is not change-notified, so a render node switching
    // DepthAwareRendering on or off is caught here. Only checked without a
    // pending structural update: removed render nodes may still be listed in
    // m_slowElems until then, and the walk re-evaluates it anyway.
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

    // Glyph caches that grew this frame: re-patch the nodes drawing from
    // them before any record or SRB is uploaded.
    if (refreshGlyphCacheTextureEntries())
        applyIncrementalUpdates(rub);

    // A backing texture change can merge previously independent bindings,
    // for example when a standalone layer moves into the shared atlas.
    if (m_textureSetSrbsDirty && m_rhi->backend() == QRhi::OpenGLES2) {
        const bool samplerConflict = std::any_of(m_textureSets.cbegin(), m_textureSets.cend(),
                                                [](const TextureSet &set) {
            return std::any_of(set.entries.cbegin(), set.entries.cend(), [&set](const TexRef &entry) {
                return set.hasSamplerConflict(entry.texture, entry.sampler);
            });
        });
        if (samplerConflict)
            rebuildScene(rub);
    }

    if (m_runClipsStale || (m_dirtyPrims.isValid()
                          && ((glesCompactRequested() && usesGlesRecords(m_rhi))
                              || desktopGlSimpleFillRequested(m_rhi))))
        classifyRunClips();

    const qint64 tPatch = logFrames ? timer.nsecsElapsed() : 0;
    m_sceneReady = !m_prims.empty() && ensureResources(rub) && ensurePipelines();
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

// One indirect command buffer per arena span, built from the same uploaded
// command data the plain multi-draw path reads. A built buffer keeps its
// commands, so it is rebuilt only after that data or the arena buffers it
// references were uploaded again; on Metal each build is a compute encoder
// of its own, which a static scene should not pay every frame. Pending
// resource updates are flushed first: the build dispatches an encode kernel
// that reads the source buffer at this point in the command stream, so this
// frame's command upload must have executed by then. A creation failure
// turns the ICB path off for good; the spans then draw through the plain
// drawIndirect calls as before.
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

// Tiled evaluation spike: bins every paint-order prim's scene-space AABB
// into a ~16-device-pixel tile grid on the CPU, uploads per-tile prim lists
// plus per-state inverse transforms, and recordDraws replaces every run
// with ONE fullscreen-triangle draw whose fragment shader walks the tile
// list front to back, compositing in a register with a single blended
// write (tileeval.frag). CPU binning is deliberate: it isolates the fine
// stage's cost (register compositing + early-out vs per-prim rasterization
// and ROP blending) before any GPU binning is built. Returns false (frame
// renders through the normal path) for any content the walker does not
// evaluate: non-quad prims, slow elements, kinds beyond FlatColor and
// RoundedRect, clips, layers, MSAA.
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

    // The visible scene rect from the inverse native-NDC projection (same
    // convention as resolveClips); it sizes the tile grid and the covering
    // triangle, which is specified in scene space and drawn through the
    // shared corrected projection so render-target Y conventions are
    // handled like any other content on every backend.
    const QMatrix4x4 invProj = projectionMatrixWithNativeNDC(0).inverted();
    const QVector4D sceneA = invProj * QVector4D(-1, -1, 0, 1);
    const QVector4D sceneB = invProj * QVector4D(1, 1, 0, 1);
    const float minX = qMin(sceneA.x(), sceneB.x());
    const float maxX = qMax(sceneA.x(), sceneB.x());
    const float minY = qMin(sceneA.y(), sceneB.y());
    const float maxY = qMax(sceneA.y(), sceneB.y());
    const float sceneW = maxX - minX;
    const float sceneH = maxY - minY;
    if (sceneW <= 0.0f || sceneH <= 0.0f)
        return false;
    const float pxPerUnit = float(deviceRect().width()) / sceneW;
    const float tileScene = 16.0f / qMax(pxPerUnit, 0.01f);
    const int tilesX = qMax(1, int(std::ceil(sceneW / tileScene)));
    const int tilesY = qMax(1, int(std::ceil(sceneH / tileScene)));
    const size_t tileCount = size_t(tilesX) * size_t(tilesY);
    if (tileCount > (1u << 20))
        return false;

    // Bin: two passes (counts, then a cursor fill) so the entries land
    // contiguously per tile, in paint order (the walker iterates each list
    // backwards for front-to-back with early-out).
    struct Binned { int x0, y0, x1, y1; quint32 prim; };
    std::vector<Binned> binned;
    binned.reserve(m_paintOrder.size());
    std::vector<quint32> counts(tileCount, 0);
    for (quint32 p : m_paintOrder) {
        const PrimRecord &pr = m_prims[p];
        if (pr.rect[2] <= 0.0f || pr.rect[3] <= 0.0f)
            continue; // degenerate (slack placeholders)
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
            continue; // offscreen: culled by construction
        }
        Binned b;
        b.x0 = qBound(0, int((sceneR.left() - minX) / tileScene), tilesX - 1);
        b.x1 = qBound(0, int((sceneR.right() - minX) / tileScene), tilesX - 1);
        b.y0 = qBound(0, int((sceneR.top() - minY) / tileScene), tilesY - 1);
        b.y1 = qBound(0, int((sceneR.bottom() - minY) / tileScene), tilesY - 1);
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
    m_tileEntryData.resize(qMax<size_t>(total, 1) * 4);
    quint32 *ent = reinterpret_cast<quint32 *>(m_tileEntryData.data());
    std::vector<quint32> cursor(tileCount, 0);
    for (const Binned &b : binned) {
        for (int y = b.y0; y <= b.y1; ++y) {
            for (int x = b.x0; x <= b.x1; ++x) {
                const size_t t = size_t(y) * tilesX + x;
                ent[hdr[t * 2 + 1] + cursor[t]++] = b.prim;
            }
        }
    }

    // Inverse scene transforms per state, rows 0/1/3 like ResolvedClip.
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
    // Oversized triangle covering the visible scene rect, in scene space;
    // the shared projection handles every backend's Y convention.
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
        ps->setShaderStages({
            { QRhiShaderStage::Vertex, m_tileVs },
            { QRhiShaderStage::Fragment, m_tileFs }
        });
        ps->setVertexInputLayout(QRhiVertexInputLayout());
        ps->setTopology(QRhiGraphicsPipeline::Triangles);
        ps->setShaderResourceBindings(m_tileSrb);
        ps->setRenderPassDescriptor(rt.rpDesc);
        ps->setSampleCount(rt.rt->sampleCount());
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

// Culling runs in a compute pass ahead of the render pass: pass A
// flags visible prims per 256-prim chunk, pass B scans chunk totals
// into bases and writes the indirect draw commands, pass C scatters
// the visible indices in paint order. The resource update batch moves
// to the compute pass so uploads land before the shaders read them;
// the returned batch is null in that case.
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
            const quint32 args[] = { phase, 0 }; // one scene at index zero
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
    // A pipeline change may invalidate native root arguments or slot mappings.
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

// Whether any texture set entry or slow element binding references the
// texture; the layer atlas uses this to detect member scenes that sample
// the atlas itself (feedback), which must not join the shared pass.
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
    // Gracefully handle the lack of a render target - some autotests may rely
    // on this in odd cases.
    if (!renderTarget().rt)
        return;

    const QSGRenderTarget &rt(renderTarget());

    // Layers queued for the shared atlas pass render first; this also
    // orders nested layers, because an unatlased parent layer reaches this
    // point (through its own grab) before recording its own pass.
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

// Records the display list into an already-begun render pass. The pass
// setup (target, clear, viewport placement) belongs to the caller, which
// is the window/layer render() today and the layer atlas pass later.
void Renderer::recordDraws(QRhiCommandBuffer *cb, const QRhiViewport &viewport, DrawBindings &bound)
{
    const bool gles = usesGlesOrderBuffer(m_orderBuf);
    const bool scissor = gles && glesRecords.at(this).basicUsesScissor;
    if (m_tiledThisFrame) {
        cb->setGraphicsPipeline(m_tilePipeline);
        cb->setViewport(viewport);
        cb->setShaderResources(m_tileSrb);
        bound.pipeline = nullptr;
        cb->draw(3);
        return;
    }

    // The viewport persists across pipeline switches (which also reset the
    // scissor of pipelines without UsesScissor), so the instanced runs set
    // it once per call. Slow runs set their own and render nodes may change
    // it, as they may the vertex inputs; the arena's are bound again after.
    bool viewportSet = false;
    const QRhiBuffer *boundArenaInstanceBuf = nullptr;
    int boundArenaIndexFormat = -1;
    for (size_t i = 0; i < m_runs.size(); ++i) {
        const Run &run = m_runs[i];
        if (run.slow) {
            bound.pipeline = nullptr;
            for (quint32 j = 0; j < run.count; ++j) {
                const quint32 primIndex = m_order[run.base + j];
                const SlowElement &e = m_slowElems[m_primSlow[primIndex]];
                if (e.renderNode)
                    drawRenderNode(e, viewport);
                else
                    drawSlowElement(e, viewport);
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
            if (scissor && run.hasClips) {
                const auto clip = scissorForClip(m_states[m_prims[m_order[run.base]].stateIndex].clipIndex);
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
                    const QRhiCommandBuffer::VertexInput records(m_orderBuf, run.base * sizeof(quint32));
                    cb->setVertexInput(0, 1, &records);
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
            // The record index rides on firstInstance (base-instance
            // support is checked upfront). One multi-draw per span of
            // same-indexedness elements; per-element draws otherwise.
            if (run.arenaSpanCount > 0) {
                for (quint32 s = 0; s < run.arenaSpanCount; ++s) {
                    const quint32 spanIndex = run.firstArenaSpan + s;
                    const ArenaSpan &span = m_arenaSpans[spanIndex];
                    QRhiIndirectCommandBuffer *icb =
                            spanIndex < m_arenaSpanIcbs.size() ? m_arenaSpanIcbs[spanIndex]
                                                               : nullptr;
                    if (icb) {
                        // Built outside the pass this frame; the default
                        // command count replays exactly the built range.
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

} // namespace QSGGpuRenderer

QT_END_NAMESPACE
