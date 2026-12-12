#!/usr/bin/env python3
"""Render a launcher's icon: the project's own icon with a runner's badge or a link's overlay in the corner.

    python campaign-icon.py badge <base.png or .ico> <runner> <target.ico>
    python campaign-icon.py overlay <base.png or .ico> <mark> <target.ico>
    python campaign-icon.py frames <large.png> <small.png> <target.ico>

`badge` draws, on every frame of the project's icon, a circle in the runner's colour with a white outline at the
bottom right, and from 32 pixels up the runner's mark in white inside it: Claude Code's orange spark for `claude`,
Antigravity's blue sparkle for `agy` (the Carbon runner), Codex's green for `codex`. The unattended run's Watch and
Stop links carry the same badge as `watch` (a white eye on violet) and `stop` (a white stop square on red). `frames`
builds a Windows icon
from two large renders of a project's icon, the detailed one for 96 pixels and up and the heavy one below.
`overlay` marks an everyday link (one a person opens, where a campaign link starts a run): the badge drawn as a
rounded square, at the badge's size and place, in the mark's colour inside the same white ring, with the mark in
white from 32 pixels up. Its marks are the
three runners' (`claude`, `codex`, `agy`), `wordpress` and `site` (a globe drawn here).

The marks are the official Claude symbol and Google Gemini sparkle (path data from their Wikimedia Commons files,
Claude_AI_symbol.svg and Google_Gemini_icon_2025.svg), trademarks of Anthropic and Google, drawn only into a
launcher icon on the operator's own machine; the Codex badge carries the OpenAI blossom logo. The `wordpress`
mark is the WordPress logo (Wikimedia Commons, WordPress_blue_logo.svg), the WordPress Foundation's trademark, drawn
the same way and only there. Everything here is the Python
standard library: PNG is read and written with zlib, the marks are rasterised from their path data, and every edge
is supersampled.
"""
from __future__ import annotations

import math
import os
from pathlib import Path
import re
import struct
import sys
import zlib

USAGE = ("usage: campaign-icon.py badge <base.png or .ico> <claude|agy|codex|watch|stop|watcher> <target.ico>\n"
         "       campaign-icon.py lane-badge <base.png or .ico> <orchestrator|lane-1..lane-8> <target.ico> [claude|agy]\n"
         "       campaign-icon.py number <badged base.png or .ico> <claude|agy|codex> <1 to 99> <target.ico>\n"
         "       campaign-icon.py overlay <base.png or .ico> <claude|agy|codex|wordpress|site> <target.ico>\n"
         "       campaign-icon.py frames <large.png> <small.png> <target.ico>")
SIZES = (16, 20, 24, 32, 40, 48, 64, 96, 128, 256)
SMALL_UP_TO = 64  # frames up to this size come from the heavier small drawing, where thin lines would close up
MARK_FROM = 32  # below this a mark is a smudge: the colour alone tells the runners apart
OVERSAMPLE = 4
RUNNERS = {
    "claude": ("#D97757", "claude"),
    "agy": ("#4C8DF6", "gemini"),
    "codex": ("#10A37F", "codex"),
}
# Top-right lane pill badges (combined with bottom-right `agy` Gemini sparkle in `lane-badge`).
LANES = {
    "orchestrator": ("#D97706", "lane-o"),
    "lane-1": ("#0D9488", "lane-1"),
    "lane-2": ("#7C3AED", "lane-2"),
    "lane-3": ("#EA580C", "lane-3"),
    # The optional helper lanes (docs/specs/2026-12-02-helper-lanes-design.md): number pill top right, job mark
    # bottom right (HELPER_JOBS) instead of the Gemini mark, so the shortcut says what the helper does.
    "lane-4": ("#DC2626", "lane-4"),
    "lane-5": ("#DB2777", "lane-5"),
    "lane-6": ("#65A30D", "lane-6"),
    "lane-7": ("#CA8A04", "lane-7"),
    "lane-8": ("#475569", "lane-8"),
}
HELPER_JOBS = {
    "lane-4": "job-kernel",      # kernel upkeep: a chip
    "lane-5": "job-review",      # review debt: a ticked clipboard
    "lane-6": "job-storage",     # drivers and storage: a disk drum
    "lane-7": "job-docs",        # docs and site: a page
    "lane-8": "job-inventory",   # Win11 parity inventory: a window
}
# The unattended run's own controls, badged like a runner: its Watch and Stop links.
CONTROLS = {
    "watch": ("#6B5BD6", "eye"),
    "stop": ("#D93A3A", "stop"),
    # The run watcher (scripts/watcher/): the badge is itself a radar scope (radar_badge_frame).
    "watcher": ("#0B1F3A", None),
}
BADGES = {**RUNNERS, **CONTROLS}
MARKS = {
    # An eye: a lens, the iris cut out of it (wound the other way), and the pupil inside.
    "eye": ("0 0 24 24", "M1 12A13 13 0 0 1 23 12A13 13 0 0 1 1 12Z"
                         "M16.2 12A4.2 4.2 0 1 0 7.8 12A4.2 4.2 0 1 0 16.2 12Z"
                         "M14.4 12A2.4 2.4 0 1 1 9.6 12A2.4 2.4 0 1 1 14.4 12Z"),
    # A stop square with rounded corners.
    "stop": ("0 0 24 24", "M7 4H17A3 3 0 0 1 20 7V17A3 3 0 0 1 17 20H7A3 3 0 0 1 4 17V7A3 3 0 0 1 7 4Z"),
    # Numbers 1 to 9 and the orchestrator's O: Inter Bold outlines (SIL OFL, resources/fonts/LICENSE-Inter), flipped into a top-left box.
    "lane-4": ("-149.0 0.0 1490.0 1490.0", "M0 1225V984L623 0H1006V979H1192V1225H1006V1490H713V1225ZM719 979V336H707L308 967V979Z"),
    "lane-5": ("-211.5 0.0 1510.0 1510.0", "M535 1510Q382 1510 262.5 1453.5Q143 1397 73.5 1298Q4 1199 0 1072H298Q302 1159 371 1213.5Q440 1268 535 1268Q647 1268 719 1194Q791 1120 791 1002Q791 883 717.5 807.5Q644 732 530 732Q463 732 401.5 759Q340 786 306 830L32 782L103 0H1005V252H356L318 629H326Q366 575 444.5 540Q523 505 619 505Q754 505 859.5 568Q965 631 1026 741.5Q1087 852 1087 995Q1087 1145 1017.5 1261Q948 1377 823.5 1443.5Q699 1510 535 1510Z"),
    "lane-6": ("-193.5 0.0 1530.0 1530.0", "M590 1530Q476 1530 370.5 1492Q265 1454 181.5 1369.5Q98 1285 49 1145Q0 1005 0 800Q0 550 74 370.5Q148 191 283 95.5Q418 0 601 0Q748 0 861 57Q974 114 1043 212.5Q1112 311 1127 433H827Q808 354 748.5 308.5Q689 263 601 263Q454 263 377 391Q300 519 300 739H310Q360 642 461 586.5Q562 531 684 531Q815 531 919 593Q1023 655 1083 763.5Q1143 872 1143 1012Q1143 1163 1073 1280Q1003 1397 878.5 1463.5Q754 1530 590 1530ZM588 1288Q698 1288 772 1211Q846 1134 846 1020Q846 908 773.5 831Q701 754 590 754Q517 754 458 790.5Q399 827 365 887.5Q331 948 331 1021Q331 1094 364.5 1155Q398 1216 456 1252Q514 1288 588 1288Z"),
    "lane-7": ("-224.5 0.0 1490.0 1490.0", "M102 1490 722 262V252H0V0H1041V256L419 1490Z"),
    "lane-8": ("-192.0 0.0 1530.0 1530.0", "M572 1530Q405 1530 276 1475.5Q147 1421 73.5 1326Q0 1231 0 1110Q0 1017 42 938.5Q84 860 157 807.5Q230 755 321 740V731Q202 706 128 614Q54 522 54 400Q54 285 121 194.5Q188 104 305 52Q422 0 572 0Q721 0 838.5 52Q956 104 1023.5 194.5Q1091 285 1091 400Q1091 522 1016 614Q941 706 825 731V740Q914 755 986.5 807.5Q1059 860 1102.5 938.5Q1146 1017 1146 1110Q1146 1231 1072 1326Q998 1421 868.5 1475.5Q739 1530 572 1530ZM572 1304Q686 1304 756.5 1243.5Q827 1183 827 1086Q827 987 754.5 923.5Q682 860 572 860Q461 860 389 923.5Q317 987 317 1086Q317 1182 387 1243Q457 1304 572 1304ZM572 636Q667 636 729.5 579Q792 522 792 433Q792 344 730.5 288.5Q669 233 572 233Q475 233 413.5 288Q352 343 352 433Q352 522 414 579Q476 636 572 636Z"),
    "digit-9": ("-195.5 -0.0 1534.0 1534.0", "M542 1534Q395 1534 281.5 1476Q168 1418 99 1319Q30 1220 15 1097H317Q335 1177 394 1224Q453 1271 542 1271Q689 1271 766.5 1142Q844 1013 844 792H834Q783 889 682.5 945Q582 1001 460 1001Q327 1001 223.5 939Q120 877 60 768Q0 659 0 519Q0 369 70 251Q140 133 264.5 66Q389 -1 555 0Q667 1 772.5 39Q878 77 961.5 162Q1045 247 1094 386.5Q1143 526 1143 731Q1143 982 1069 1162Q995 1342 860 1438Q725 1534 542 1534ZM553 777Q626 777 685 740.5Q744 704 778.5 643.5Q813 583 813 509Q813 437 779.5 377Q746 317 688 280.5Q630 244 555 244Q482 244 423.5 279.5Q365 315 331 375.5Q297 436 297 511Q297 624 369.5 700.5Q442 777 553 777Z"),
    "job-kernel": ("0 0 24 24", "M6.00 6.00L18.00 6.00L18.00 18.00L6.00 18.00ZM9.00 15.00L15.00 15.00L15.00 9.00L9.00 9.00ZM10.60 10.60L13.40 10.60L13.40 13.40L10.60 13.40ZM7.30 2.50L9.10 2.50L9.10 6.00L7.30 6.00ZM7.30 18.00L9.10 18.00L9.10 21.50L7.30 21.50ZM2.50 7.30L6.00 7.30L6.00 9.10L2.50 9.10ZM18.00 7.30L21.50 7.30L21.50 9.10L18.00 9.10ZM11.10 2.50L12.90 2.50L12.90 6.00L11.10 6.00ZM11.10 18.00L12.90 18.00L12.90 21.50L11.10 21.50ZM2.50 11.10L6.00 11.10L6.00 12.90L2.50 12.90ZM18.00 11.10L21.50 11.10L21.50 12.90L18.00 12.90ZM14.90 2.50L16.70 2.50L16.70 6.00L14.90 6.00ZM14.90 18.00L16.70 18.00L16.70 21.50L14.90 21.50ZM2.50 14.90L6.00 14.90L6.00 16.70L2.50 16.70ZM18.00 14.90L21.50 14.90L21.50 16.70L18.00 16.70Z"),
    "job-review": ("0 0 24 24", "M5.00 4.50L19.00 4.50L19.00 22.00L5.00 22.00ZM9.00 2.50L15.00 2.50L15.00 6.50L9.00 6.50ZM11.20 16.80L17.30 10.70L15.60 9.00L11.20 13.40L9.30 11.50L7.60 13.20Z"),
    "job-storage": ("0 0 24 24", "M19.50 6.00L19.41 6.47L19.13 6.93L18.68 7.36L18.07 7.76L17.30 8.12L16.41 8.43L15.40 8.67L14.32 8.85L13.17 8.96L12.00 9.00L10.83 8.96L9.68 8.85L8.60 8.67L7.59 8.43L6.70 8.12L5.93 7.76L5.32 7.36L4.87 6.93L4.59 6.47L4.50 6.00L4.59 5.53L4.87 5.07L5.32 4.64L5.93 4.24L6.70 3.88L7.59 3.57L8.60 3.33L9.68 3.15L10.83 3.04L12.00 3.00L13.17 3.04L14.32 3.15L15.40 3.33L16.41 3.57L17.30 3.88L18.07 4.24L18.68 4.64L19.13 5.07L19.41 5.53ZM4.50 7.90L19.50 7.90L19.50 11.50L4.50 11.50ZM19.50 11.50L19.41 11.97L19.13 12.43L18.68 12.86L18.07 13.26L17.30 13.62L16.41 13.93L15.40 14.17L14.32 14.35L13.17 14.46L12.00 14.50L10.83 14.46L9.68 14.35L8.60 14.17L7.59 13.93L6.70 13.62L5.93 13.26L5.32 12.86L4.87 12.43L4.59 11.97L4.50 11.50L4.59 11.03L4.87 10.57L5.32 10.14L5.93 9.74L6.70 9.38L7.59 9.07L8.60 8.83L9.68 8.65L10.83 8.54L12.00 8.50L13.17 8.54L14.32 8.65L15.40 8.83L16.41 9.07L17.30 9.38L18.07 9.74L18.68 10.14L19.13 10.57L19.41 11.03ZM4.50 13.40L19.50 13.40L19.50 17.00L4.50 17.00ZM19.50 17.00L19.41 17.47L19.13 17.93L18.68 18.36L18.07 18.76L17.30 19.12L16.41 19.43L15.40 19.67L14.32 19.85L13.17 19.96L12.00 20.00L10.83 19.96L9.68 19.85L8.60 19.67L7.59 19.43L6.70 19.12L5.93 18.76L5.32 18.36L4.87 17.93L4.59 17.47L4.50 17.00L4.59 16.53L4.87 16.07L5.32 15.64L5.93 15.24L6.70 14.88L7.59 14.57L8.60 14.33L9.68 14.15L10.83 14.04L12.00 14.00L13.17 14.04L14.32 14.15L15.40 14.33L16.41 14.57L17.30 14.88L18.07 15.24L18.68 15.64L19.13 16.07L19.41 16.53ZM16.94 5.75L16.76 5.51L16.46 5.27L16.05 5.06L15.54 4.87L14.94 4.71L14.27 4.57L13.55 4.48L12.78 4.42L12.00 4.40L11.22 4.42L10.45 4.48L9.73 4.57L9.06 4.71L8.46 4.87L7.95 5.06L7.54 5.27L7.24 5.51L7.06 5.75L7.00 6.00L7.06 6.25L7.24 6.49L7.54 6.73L7.95 6.94L8.46 7.13L9.06 7.29L9.73 7.43L10.45 7.52L11.22 7.58L12.00 7.60L12.78 7.58L13.55 7.52L14.27 7.43L14.94 7.29L15.54 7.13L16.05 6.94L16.46 6.73L16.76 6.49L16.94 6.25L17.00 6.00Z"),
    "job-docs": ("0 0 24 24", "M5.00 2.50L14.50 2.50L19.00 7.00L19.00 21.50L5.00 21.50ZM14.50 2.50L14.50 7.00L19.00 7.00ZM8.00 12.10L16.00 12.10L16.00 10.50L8.00 10.50ZM8.00 15.60L16.00 15.60L16.00 14.00L8.00 14.00ZM8.00 19.10L16.00 19.10L16.00 17.50L8.00 17.50Z"),
    "job-inventory": ("0 0 24 24", "M3.00 4.00L21.00 4.00L21.00 20.00L3.00 20.00ZM5.00 7.60L19.00 7.60L19.00 6.00L5.00 6.00ZM5.00 13.00L11.40 13.00L11.40 9.60L5.00 9.60ZM5.00 18.40L11.40 18.40L11.40 15.00L5.00 15.00ZM12.60 13.00L19.00 13.00L19.00 9.60L12.60 9.60ZM12.60 18.40L19.00 18.40L19.00 15.00L12.60 15.00Z"),
    # Lanes 1 to 3 and the orchestrator (Inter Bold, as above).
    "lane-o": ("-70.0 0.0 1530.0 1530.0", "M695 1530Q498 1530 340.5 1440Q183 1350 91.5 1179Q0 1008 0 766Q0 523 91.5 351.5Q183 180 340.5 90Q498 0 695 0Q893 0 1050 90Q1207 180 1298.5 351.5Q1390 523 1390 766Q1390 1009 1298.5 1179.5Q1207 1350 1050 1440Q893 1530 695 1530ZM695 1259Q869 1259 974.5 1132.5Q1080 1006 1080 766Q1080 525 974.5 398Q869 271 695 271Q522 271 416 398.5Q310 526 310 766Q310 1005 416 1132Q522 1259 695 1259Z"),
    "lane-1": ("-417.0 0.0 1490.0 1490.0", "M656 0V1490H351V269H341L0 510V231L329 0Z"),
    "lane-2": ("-221.0 0.0 1510.0 1510.0", "M14 1510V1290L542 795Q643 696 697.5 622.5Q752 549 752 459Q752 359 686.5 301.5Q621 244 521 244Q417 244 354.5 306Q292 368 292 477H0Q0 332 66.5 224.5Q133 117 251 58.5Q369 0 523 0Q681 0 799 56.5Q917 113 982.5 212Q1048 311 1048 440Q1048 523 1015.5 604Q983 685 899.5 785.5Q816 886 663 1026L438 1248V1259H1068V1510Z"),
    "lane-3": ("-200.5 0.0 1530.0 1530.0", "M560 1530Q398 1530 272.5 1474.5Q147 1419 74.5 1320Q2 1221 0 1092H307Q311 1176 383 1226.5Q455 1277 561 1277Q671 1277 741 1220.5Q811 1164 811 1073Q811 981 737 922.5Q663 864 533 864H395V637H533Q642 637 710.5 582Q779 527 779 437Q779 351 719.5 297.5Q660 244 563 244Q466 244 395.5 295Q325 346 323 433H29Q31 306 102 208Q173 110 293.5 55Q414 0 565 0Q718 0 833 56Q948 112 1011.5 207Q1075 302 1075 418Q1075 544 997.5 627.5Q920 711 796 735V746Q959 767 1044 860.5Q1129 954 1129 1093Q1129 1220 1056 1318.5Q983 1417 854.5 1473.5Q726 1530 560 1530Z"),
    # OpenAI blossom: Wikimedia Commons, OpenAI_logo_2025_(symbol).svg.
    "codex": ('1.68 1.75 16.65 16.5', 'M11.248 18.25q-.825 0-1.568-.314a4.3 4.3 0 0 1-1.32-.874 4 4 0 0 1-1.304.214 4 4 0 0 1-2.046-.544 4.27 4.27 0 0 1-1.518-1.485 4 4 0 0 1-.56-2.095q0-.48.131-1.04A4.4 4.4 0 0 1 2.04 10.71a4.07 4.07 0 0 1 .017-3.4 4.2 4.2 0 0 1 1.056-1.418 3.8 3.8 0 0 1 1.6-.842 3.9 3.9 0 0 1 .76-1.683q.593-.759 1.451-1.188a4.04 4.04 0 0 1 1.832-.429q.825 0 1.567.313.742.314 1.32.875a4 4 0 0 1 1.304-.215q1.106 0 2.046.545a4.14 4.14 0 0 1 1.501 1.485q.578.941.578 2.095 0 .48-.132 1.04.66.61 1.023 1.419.363.792.363 1.666 0 .892-.38 1.717a4.3 4.3 0 0 1-1.072 1.435 3.8 3.8 0 0 1-1.584.825 3.8 3.8 0 0 1-.775 1.683 4.06 4.06 0 0 1-1.436 1.188 4.04 4.04 0 0 1-1.832.429m-4.076-2.062q.825 0 1.435-.347l3.103-1.782a.36.36 0 0 0 .164-.313v-1.42L7.881 14.62a.67.67 0 0 1-.726 0l-3.118-1.798a.5.5 0 0 1-.017.115v.198q0 .841.396 1.551.413.693 1.139 1.089a3.2 3.2 0 0 0 1.617.412m.165-2.69a.4.4 0 0 0 .181.05q.083 0 .165-.05l1.238-.71-3.977-2.31a.7.7 0 0 1-.363-.643v-3.58q-.825.362-1.32 1.122a2.9 2.9 0 0 0-.495 1.65q0 .809.413 1.55.412.743 1.072 1.123zm3.91 3.663q.875 0 1.585-.396a2.96 2.96 0 0 0 1.534-2.64v-3.564a.32.32 0 0 0-.165-.297l-1.254-.726v4.604a.7.7 0 0 1-.363.643l-3.119 1.799a3 3 0 0 0 1.783.577m.627-6.039V8.878L10.01 7.822 8.129 8.878v2.244l1.881 1.056zM7.057 5.859a.7.7 0 0 1 .363-.644l3.119-1.798a3 3 0 0 0-1.782-.578q-.874 0-1.584.396A2.96 2.96 0 0 0 6.05 4.324a3.07 3.07 0 0 0-.396 1.551v3.547q0 .199.165.314l1.237.726zm8.383 7.887q.825-.364 1.303-1.123.495-.758.495-1.65a3.15 3.15 0 0 0-.412-1.55q-.413-.743-1.073-1.123l-3.086-1.782q-.099-.065-.181-.049a.3.3 0 0 0-.165.05l-1.238.692 3.993 2.327a.6.6 0 0 1 .264.264.64.64 0 0 1 .1.363zm-3.317-8.382a.63.63 0 0 1 .726 0l3.135 1.831v-.297q0-.792-.396-1.501a2.86 2.86 0 0 0-1.105-1.155q-.71-.43-1.65-.43-.825 0-1.436.347L8.294 5.941a.36.36 0 0 0-.165.314v1.418z'),
    "claude": ("0 0 100 100", "m19.6 66.5 19.7-11 .3-1-.3-.5h-1l-3.3-.2-11.2-.3L14 53l-9.5-.5-2.4-.5L0 49l.2-1.5 2-1.3 2.9.2 6.3.5 9.5.6 6.9.4L38 49.1h1.6l.2-.7-.5-.4-.4-.4L29 41l-10.6-7-5.6-4.1-3-2-1.5-2-.6-4.2 2.7-3 3.7.3.9.2 3.7 2.9 8 6.1L37 36l1.5 1.2.6-.4.1-.3-.7-1.1L33 25l-6-10.4-2.7-4.3-.7-2.6c-.3-1-.4-2-.4-3l3.1-4.2L28 0l4.2.6L33.8 2l2.6 6 4.1 9.3L47 29.9l2 3.8 1 3.4.3 1h.7v-.5l.5-7.2 1-8.7 1-11.2.3-3.2 1.6-3.8 3-2L61 2.6l2 2.9-.3 1.8-1.1 7.7L59 27.1l-1.5 8.2h.9l1-1.1 4.1-5.4 6.9-8.6 3-3.5L77 13l2.3-1.8h4.3l3.1 4.7-1.4 4.9-4.4 5.6-3.7 4.7-5.3 7.1-3.2 5.7.3.4h.7l12-2.6 6.4-1.1 7.6-1.3 3.5 1.6.4 1.6-1.4 3.4-8.2 2-9.6 2-14.3 3.3-.2.1.2.3 6.4.6 2.8.2h6.8l12.6 1 3.3 2 1.9 2.7-.3 2-5.1 2.6-6.8-1.6-16-3.8-5.4-1.3h-.8v.4l4.6 4.5 8.3 7.5L89 80.1l.5 2.4-1.3 2-1.4-.2-9.2-7-3.6-3-8-6.8h-.5v.7l1.8 2.7 9.8 14.7.5 4.5-.7 1.4-2.6 1-2.7-.6-5.8-8-6-9-4.7-8.2-.5.4-2.9 30.2-1.3 1.5-3 1.2-2.5-2-1.4-3 1.4-6.2 1.6-8 1.3-6.4 1.2-7.9.7-2.6v-.2H49L43 72l-9 12.3-7.2 7.6-1.7.7-3-1.5.3-2.8L24 86l10-12.8 6-7.9 4-4.6-.1-.5h-.3L17.2 77.4l-4.7.6-2-2 .2-3 1-1 8-5.5Z"),
    "gemini": ("0 0 65 65", "M32.447 0c.68 0 1.273.465 1.439 1.125a38.904 38.904 0 001.999 5.905c2.152 5 5.105 9.376 8.854 13.125 3.751 3.75 8.126 6.703 13.125 8.855a38.98 38.98 0 005.906 1.999c.66.166 1.124.758 1.124 1.438 0 .68-.464 1.273-1.125 1.439a38.902 38.902 0 00-5.905 1.999c-5 2.152-9.375 5.105-13.125 8.854-3.749 3.751-6.702 8.126-8.854 13.125a38.973 38.973 0 00-2 5.906 1.485 1.485 0 01-1.438 1.124c-.68 0-1.272-.464-1.438-1.125a38.913 38.913 0 00-2-5.905c-2.151-5-5.103-9.375-8.854-13.125-3.75-3.749-8.125-6.702-13.125-8.854a38.973 38.973 0 00-5.905-2A1.485 1.485 0 010 32.448c0-.68.465-1.272 1.125-1.438a38.903 38.903 0 005.905-2c5-2.151 9.376-5.104 13.125-8.854 3.75-3.749 6.703-8.125 8.855-13.125a38.972 38.972 0 001.999-5.905A1.485 1.485 0 0132.447 0z"),
}



def _globe() -> str:
    """The `site` mark, drawn here and nobody's trademark: a globe of one circle, an upright ellipse and three
    horizontal lines, as fill path data in a 24-unit box (each ring an outer outline and an inner one wound the other
    way, so the nonzero fill leaves its inside open)."""
    def ring(rx_out: float, ry_out: float, rx_in: float, ry_in: float) -> str:
        def oval(rx: float, ry: float, sweep: int) -> str:
            return (f"M{12 - rx:g} 12a{rx:g} {ry:g} 0 1 {sweep} {2 * rx:g} 0"
                    f"a{rx:g} {ry:g} 0 1 {sweep} {-2 * rx:g} 0z")
        return oval(rx_out, ry_out, 1) + oval(rx_in, ry_in, 0)

    lines = ""
    for y in (6.5, 12.0, 17.5):
        half = math.sqrt(9.6 ** 2 - (y - 12) ** 2)
        lines += f"M{12 - half:.3f} {y - 0.9:g}H{12 + half:.3f}V{y + 0.9:g}H{12 - half:.3f}z"
    return ring(11, 11, 9.2, 9.2) + ring(4.6, 11, 2.8, 9.2) + lines


MARKS["site"] = ("0 0 24 24", _globe())
# The WordPress logo, the W in its ring: Wikimedia Commons, WordPress_blue_logo.svg, its five paths joined, each opening with an absolute M (and the third its first line written as a relative l) as it does on its own. The
# WordPress Foundation's trademark, drawn only into a launcher icon on the operator's own machine.
MARKS["wordpress"] = ("0 0 122.52 122.523", "M8.708 61.26c0 20.802 12.089 38.779 29.619 47.298l-25.069-68.686c-2.916 6.536-4.55 13.769-4.55 21.388z" "M96.74 58.608c0-6.495-2.333-10.993-4.334-14.494-2.664-4.329-5.161-7.995-5.161-12.324 0-4.831 3.664-9.328 8.825-9.328.233 0 .454.029.681.042-9.35-8.566-21.807-13.796-35.489-13.796-18.36 0-34.513 9.42-43.91 23.688 1.233.037 2.395.063 3.382.063 5.497 0 14.006-.667 14.006-.667 2.833-.167 3.167 3.994.337 4.329 0 0-2.847.335-6.015.501l19.138 56.925 11.501-34.493-8.188-22.434c-2.83-.166-5.511-.501-5.511-.501-2.832-.166-2.5-4.496.332-4.329 0 0 8.679.667 13.843.667 5.496 0 14.006-.667 14.006-.667 2.835-.167 3.168 3.994.337 4.329 0 0-2.853.335-6.015.501l18.992 56.494 5.242-17.517c2.272-7.269 4.001-12.49 4.001-16.989z" "M62.184 65.857l-15.768 45.819c4.708 1.384 9.687 2.141 14.846 2.141 6.12 0 11.989-1.058 17.452-2.979-.141-.225-.269-.464-.374-.724z" "M107.376 36.046c.226 1.674.354 3.471.354 5.404 0 5.333-.996 11.328-3.996 18.824l-16.053 46.413c15.624-9.111 26.133-26.038 26.133-45.426.001-9.137-2.333-17.729-6.438-25.215z" "M61.262 0c-33.779 0-61.262 27.481-61.262 61.26 0 33.783 27.483 61.263 61.262 61.263 33.778 0 61.265-27.48 61.265-61.263-.001-33.779-27.487-61.26-61.265-61.26zm0 119.715c-32.23 0-58.453-26.223-58.453-58.455 0-32.23 26.222-58.451 58.453-58.451 32.229 0 58.45 26.221 58.45 58.451 0 32.232-26.221 58.455-58.45 58.455z")
# An everyday link's mark: (the filled square's colour, the mark drawn in white). The agents keep their runner
# colours; WordPress is its own blue, and a site link the globe.
OVERLAYS = {**RUNNERS, "wordpress": ("#21759B", "wordpress"), "site": ("#2563EB", "site")}


# --- PNG ---------------------------------------------------------------------------------------------------------

def read_png(data: bytes) -> tuple[int, int, bytearray]:
    """(width, height, RGBA bytes) of an 8-bit PNG (greyscale, RGB, palette, with or without alpha)."""
    if data[:8] != b"\x89PNG\r\n\x1a\n":
        raise ValueError("not a PNG")
    pos, idat, palette, alpha_table = 8, bytearray(), None, None
    width = height = depth = colour = interlace = 0
    while pos < len(data):
        length, kind = struct.unpack_from(">I4s", data, pos)
        body = data[pos + 8:pos + 8 + length]
        pos += 12 + length
        if kind == b"IHDR":
            width, height, depth, colour, _, _, interlace = struct.unpack(">IIBBBBB", body)
        elif kind == b"PLTE":
            palette = body
        elif kind == b"tRNS":
            alpha_table = body
        elif kind == b"IDAT":
            idat += body
        elif kind == b"IEND":
            break
    if depth != 8 or interlace:
        raise ValueError("only 8-bit, non-interlaced PNG is read")
    channels = {0: 1, 2: 3, 3: 1, 4: 2, 6: 4}[colour]
    stride = width * channels
    raw = zlib.decompress(bytes(idat))
    rows, prev, pos = [], bytearray(stride), 0
    for _ in range(height):
        kind, line = raw[pos], bytearray(raw[pos + 1:pos + 1 + stride])
        pos += 1 + stride
        for i in range(stride):
            left = line[i - channels] if i >= channels else 0
            up = prev[i]
            corner = prev[i - channels] if i >= channels else 0
            if kind == 1:
                line[i] = (line[i] + left) & 255
            elif kind == 2:
                line[i] = (line[i] + up) & 255
            elif kind == 3:
                line[i] = (line[i] + (left + up) // 2) & 255
            elif kind == 4:
                p = left + up - corner
                pa, pb, pc = abs(p - left), abs(p - up), abs(p - corner)
                line[i] = (line[i] + (left if pa <= pb and pa <= pc else up if pb <= pc else corner)) & 255
        rows.append(line)
        prev = line
    out = bytearray(width * height * 4)
    for y, line in enumerate(rows):
        for x in range(width):
            o = (y * width + x) * 4
            if colour == 6:
                out[o:o + 4] = line[x * 4:x * 4 + 4]
            elif colour == 2:
                out[o:o + 4] = bytes(line[x * 3:x * 3 + 3]) + b"\xff"
            elif colour == 0:
                out[o:o + 4] = bytes((line[x],) * 3) + b"\xff"
            elif colour == 4:
                out[o:o + 4] = bytes((line[x * 2],) * 3) + bytes((line[x * 2 + 1],))
            else:
                if palette is None:
                    raise ValueError("a palette PNG without its palette")
                index = line[x]
                alpha = alpha_table[index] if alpha_table and index < len(alpha_table) else 255
                out[o:o + 4] = bytes(palette[index * 3:index * 3 + 3]) + bytes((alpha,))
    return width, height, out


def write_png(width: int, height: int, rgba: bytes | bytearray) -> bytes:
    raw = b"".join(b"\x00" + bytes(rgba[y * width * 4:(y + 1) * width * 4]) for y in range(height))

    def chunk(kind, body):
        return struct.pack(">I", len(body)) + kind + body + struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0))
            + chunk(b"IDAT", zlib.compress(raw, 9)) + chunk(b"IEND", b""))


def resize(width: int, height: int, rgba: bytes | bytearray, size: int) -> bytearray:
    """Area-average `rgba` to `size` square, weighting colour by alpha so a transparent edge brings no dark fringe."""
    out = bytearray(size * size * 4)
    sx, sy = width / size, height / size
    for y in range(size):
        y0, y1 = y * sy, (y + 1) * sy
        for x in range(size):
            x0, x1 = x * sx, (x + 1) * sx
            r = g = b = a = weight = 0.0
            for yy in range(int(y0), min(height, math.ceil(y1))):
                wy = min(y1, yy + 1) - max(y0, yy)
                for xx in range(int(x0), min(width, math.ceil(x1))):
                    w = wy * (min(x1, xx + 1) - max(x0, xx))
                    o = (yy * width + xx) * 4
                    pa = rgba[o + 3] * w
                    r += rgba[o] * pa
                    g += rgba[o + 1] * pa
                    b += rgba[o + 2] * pa
                    a += pa
                    weight += w
            o = (y * size + x) * 4
            if a > 0:
                out[o:o + 4] = bytes((round(r / a), round(g / a), round(b / a), min(255, round(a / weight))))
    return out


def pack_ico(frames: list[tuple[int, bytes]]) -> bytes:
    """A Windows icon holding each (size, PNG) frame, smallest first."""
    frames = sorted(frames)
    head = struct.pack("<HHH", 0, 1, len(frames))
    offset = 6 + 16 * len(frames)
    entries, blobs = b"", b""
    for size, png in frames:
        side = 0 if size >= 256 else size
        entries += struct.pack("<BBBBHHII", side, side, 0, 0, 1, 32, len(png), offset)
        offset += len(png)
        blobs += png
    return head + entries + blobs


def read_ico(data: bytes) -> dict[int, tuple[int, int, bytearray]]:
    """The PNG frames of a Windows icon, by size."""
    count = struct.unpack_from("<HHH", data, 0)[2]
    frames = {}
    for i in range(count):
        w, _, _, _, _, _, length, offset = struct.unpack_from("<BBBBHHII", data, 6 + 16 * i)
        blob = data[offset:offset + length]
        if blob[:8] == b"\x89PNG\r\n\x1a\n":
            frames[w or 256] = read_png(blob)
    if not frames:
        raise ValueError("the icon holds no PNG frame")
    return frames


# --- shapes ------------------------------------------------------------------------------------------------------

def _tokens(path: str):
    for match in re.finditer(r"[MmLlHhVvCcSsQqTtAaZz]|-?(?:\d+\.?\d*|\.\d+)(?:[eE][-+]?\d+)?", path):
        yield match.group(0)


def flatten_path(path: str, steps: int = 12) -> list[list[tuple[float, float]]]:
    """The subpaths of an SVG path as polygons: lines kept, curves and arcs cut into short segments."""
    tokens = list(_tokens(path))
    polygons, current = [], []
    x = y = sx = sy = 0.0
    last_control = None
    command = None
    i = 0

    def number():
        nonlocal i
        value = float(tokens[i])
        i += 1
        return value

    def flag():
        # Arc flags may be packed with what follows them ("001.999" is flags 0, 0 and the number 1.999).
        # An arc flag is one character, so the rest of a packed token is the next value.
        nonlocal i
        token = tokens[i]
        if len(token) > 1:
            tokens[i] = token[1:]
            return float(token[0])
        i += 1
        return float(token)

    while i < len(tokens):
        if re.fullmatch(r"[A-Za-z]", tokens[i]):
            command = tokens[i]
            i += 1
            if command in "Zz":
                if current:
                    polygons.append(current)
                current, x, y = [], sx, sy
                last_control = None
                continue
        if command is None:
            raise ValueError("a path must start with a command")
        rel = command.islower()
        kind = command.upper()
        if kind == "M":
            nx, ny = number(), number()
            x, y = (x + nx, y + ny) if rel else (nx, ny)
            if current:
                polygons.append(current)
            current, sx, sy = [(x, y)], x, y
            command = "l" if rel else "L"
            last_control = None
        elif kind in "LHV":
            if kind == "L":
                nx, ny = number(), number()
                x, y = (x + nx, y + ny) if rel else (nx, ny)
            elif kind == "H":
                n = number()
                x = x + n if rel else n
            else:
                n = number()
                y = y + n if rel else n
            current.append((x, y))
            last_control = None
        elif kind in "CS":
            if kind == "C":
                c1 = (number(), number())
                c1 = (x + c1[0], y + c1[1]) if rel else c1
            else:
                c1 = (2 * x - last_control[0], 2 * y - last_control[1]) if last_control else (x, y)
            c2, end = (number(), number()), (number(), number())
            if rel:
                c2, end = (x + c2[0], y + c2[1]), (x + end[0], y + end[1])
            for step in range(1, steps + 1):
                t = step / steps
                u = 1 - t
                current.append((u ** 3 * x + 3 * u * u * t * c1[0] + 3 * u * t * t * c2[0] + t ** 3 * end[0],
                                u ** 3 * y + 3 * u * u * t * c1[1] + 3 * u * t * t * c2[1] + t ** 3 * end[1]))
            last_control, (x, y) = c2, end
        elif kind in "QT":
            if kind == "Q":
                c = (number(), number())
                c = (x + c[0], y + c[1]) if rel else c
            else:
                c = (2 * x - last_control[0], 2 * y - last_control[1]) if last_control else (x, y)
            end = (number(), number())
            end = (x + end[0], y + end[1]) if rel else end
            for step in range(1, steps + 1):
                t = step / steps
                u = 1 - t
                current.append((u * u * x + 2 * u * t * c[0] + t * t * end[0],
                                u * u * y + 2 * u * t * c[1] + t * t * end[1]))
            last_control, (x, y) = c, end
        elif kind == "A":
            rx, ry, rotation = abs(number()), abs(number()), number()
            large, sweep = flag(), flag()
            end = (number(), number())
            end = (x + end[0], y + end[1]) if rel else end
            current.extend(_arc(x, y, rx, ry, rotation, bool(large), bool(sweep), end[0], end[1], steps))
            (x, y), last_control = end, None
        else:
            raise ValueError(f"unsupported path command {command!r}")
    if current:
        polygons.append(current)
    return polygons


def _arc(x1, y1, rx, ry, rotation, large, sweep, x2, y2, steps):
    """An SVG elliptical arc as points (the endpoint-to-centre conversion of the SVG specification, F.6.5)."""
    if rx == 0 or ry == 0 or (x1, y1) == (x2, y2):
        return [(x2, y2)]
    phi = math.radians(rotation)
    cos, sin = math.cos(phi), math.sin(phi)
    dx, dy = (x1 - x2) / 2, (y1 - y2) / 2
    xp, yp = cos * dx + sin * dy, -sin * dx + cos * dy
    scale = xp * xp / (rx * rx) + yp * yp / (ry * ry)
    if scale > 1:
        rx, ry = rx * math.sqrt(scale), ry * math.sqrt(scale)
    num = rx * rx * ry * ry - rx * rx * yp * yp - ry * ry * xp * xp
    den = rx * rx * yp * yp + ry * ry * xp * xp
    coef = math.sqrt(max(0.0, num / den)) * (-1 if large == sweep else 1)
    cxp, cyp = coef * rx * yp / ry, -coef * ry * xp / rx
    cx = cos * cxp - sin * cyp + (x1 + x2) / 2
    cy = sin * cxp + cos * cyp + (y1 + y2) / 2

    def angle(ux, uy, vx, vy):
        a = math.atan2(ux * vy - uy * vx, ux * vx + uy * vy)
        return a
    start = angle(1, 0, (xp - cxp) / rx, (yp - cyp) / ry)
    delta = angle((xp - cxp) / rx, (yp - cyp) / ry, (-xp - cxp) / rx, (-yp - cyp) / ry)
    if not sweep and delta > 0:
        delta -= 2 * math.pi
    elif sweep and delta < 0:
        delta += 2 * math.pi
    points = []
    for step in range(1, steps + 1):
        t = start + delta * step / steps
        ex, ey = rx * math.cos(t), ry * math.sin(t)
        points.append((cos * ex - sin * ey + cx, sin * ex + cos * ey + cy))
    return points


def coverage(polygons, size: int, scale: float, dx: float, dy: float, samples: int = OVERSAMPLE) -> list[float]:
    """Nonzero-fill coverage (0 to 1) of `polygons`, scaled and moved, over a `size`-square grid."""
    edges = []
    for poly in polygons:
        pts = [(px * scale + dx, py * scale + dy) for px, py in poly]
        for (ax, ay), (bx, by) in zip(pts, pts[1:] + pts[:1]):
            if ay != by:
                edges.append((ax, ay, bx, by, 1 if by > ay else -1))
    cover = [0.0] * (size * size)
    sub = 1.0 / samples
    for py in range(size):
        for sy_ in range(samples):
            yy = py + (sy_ + 0.5) * sub
            crossings = []
            for ax, ay, bx, by, wind in edges:
                if (ay <= yy < by) or (by <= yy < ay):
                    crossings.append((ax + (yy - ay) * (bx - ax) / (by - ay), wind))
            crossings.sort()
            total = 0
            for (xa, wa), (xb, _) in zip(crossings, crossings[1:]):
                total += wa
                if total == 0:
                    continue
                for px in range(max(0, int(xa)), min(size, math.ceil(xb))):
                    for sx_ in range(samples):
                        xx = px + (sx_ + 0.5) * sub
                        if xa <= xx < xb:
                            cover[py * size + px] += 1.0 / (samples * samples)
    return cover


def circle(cx: float, cy: float, r: float, points: int = 96) -> list[tuple[float, float]]:
    return [(cx + r * math.cos(2 * math.pi * k / points), cy + r * math.sin(2 * math.pi * k / points))
            for k in range(points)]


def blend(rgba: bytearray, size: int, cover: list[float], colour: tuple[int, int, int]) -> None:
    for i, c in enumerate(cover):
        if c <= 0:
            continue
        c = min(1.0, c)
        o = i * 4
        a0 = rgba[o + 3] / 255
        a = c + a0 * (1 - c)
        for k in range(3):
            rgba[o + k] = round((colour[k] * c + rgba[o + k] * a0 * (1 - c)) / a) if a else 0
        rgba[o + 3] = round(a * 255)


def hex_colour(value: str) -> tuple[int, int, int]:
    if not re.fullmatch(r"#[0-9A-Fa-f]{6}", value):
        raise ValueError(f"{value!r} is not a #RRGGBB colour")
    return int(value[1:3], 16), int(value[3:5], 16), int(value[5:7], 16)


def badge_frame(size: int, rgba: bytearray, fill: str, mark: str | None) -> bytearray:
    """`rgba` (a `size`-square frame) with the runner's badge in the bottom right: Office's geometry, a white ring
    around the runner's colour, and the mark in white from MARK_FROM pixels up."""
    out = bytearray(rgba)
    radius = size * 0.24
    centre = size - radius - max(0.25, size * 0.01)
    ring = max(1.0, size * 0.025)
    blend(out, size, coverage([circle(centre, centre, radius)], size, 1, 0, 0), (255, 255, 255))
    blend(out, size, coverage([circle(centre, centre, radius - ring)], size, 1, 0, 0), hex_colour(fill))
    if mark and size >= MARK_FROM:
        box, path = MARKS[mark]
        bx, by, bw, bh = (float(v) for v in box.split())
        side = radius * 1.15
        scale = side / max(bw, bh)
        polys = flatten_path(path)
        left, top = centre - (bx + bw / 2) * scale, centre - (by + bh / 2) * scale
        blend(out, size, coverage(polys, size, scale, left, top), (255, 255, 255))
    return out


def radar_badge_frame(size: int, rgba: bytearray) -> bytearray:
    """`rgba` with the watcher's badge in the bottom right: the badge disc is a radar scope filling the whole
    badge (white ring, navy face, a cyan sweep from noon to three o'clock, a centre and lane blips, the one in the sweep cut out in the face's navy),
    not a mark inside a disc. Below MARK_FROM pixels only the face and the sweep are drawn."""
    out = bytearray(rgba)
    radius = size * 0.24
    c = size - radius - max(0.25, size * 0.01)
    ring = max(1.0, size * 0.025)
    face = radius - ring

    def fill(polys, colour):
        blend(out, size, coverage(polys, size, 1, 0, 0), hex_colour(colour))

    def disc(x, y, r):
        return circle(c + x * face, c + y * face, r * face)

    def hole(x, y, r):
        return list(reversed(disc(x, y, r)))

    fill([circle(c, c, radius)], "#FFFFFF")
    fill([circle(c, c, face)], "#0B1F3A")
    if size >= MARK_FROM:
        w = max(0.6, face * 0.06)
        fill([disc(0, 0, 0.62), hole(0, 0, 0.62 - w / face),
              [(c - w / 2, c - face), (c + w / 2, c - face), (c + w / 2, c + face), (c - w / 2, c + face)],
              [(c - face, c - w / 2), (c + face, c - w / 2), (c + face, c + w / 2), (c - face, c + w / 2)]],
             "#1E6A86")
    sweep = [(c, c)] + [(c + face * math.sin(math.radians(a)), c - face * math.cos(math.radians(a)))
                        for a in range(0, 91, 5)]
    fill([sweep], "#22D3EE")
    if size >= MARK_FROM:
        fill([disc(-0.42, 0.4, 0.12), disc(0.3, 0.55, 0.12), disc(-0.4, -0.38, 0.12), disc(0, 0, 0.11)], "#FFFFFF")
        fill([disc(0.42, -0.36, 0.13)], "#0B1F3A")
    number_pill(out, size, "#0891B2", "digit-9")   # the watcher is lane 9 on the desktop (operator 2026-12-02)
    return out


def base_frames(source: Path) -> dict[int, tuple[int, int, bytearray]]:
    data = source.read_bytes()
    if data[:4] == b"\x00\x00\x01\x00":
        return read_ico(data)
    return {0: read_png(data)}


def frame_at(frames: dict, size: int) -> bytearray:
    """The base frame of exactly `size` pixels, or the smallest larger one area-averaged down."""
    if size in frames and frames[size][0] == size:
        return bytearray(frames[size][2])
    larger = sorted(k for k in frames if (frames[k][0] >= size)) or sorted(frames, key=lambda k: -frames[k][0])
    width, height, rgba = frames[larger[0]]
    return resize(width, height, rgba, size)


def rounded_square(x: float, y: float, side: float, radius: float, steps: int = 16) -> list[tuple[float, float]]:
    """A square from (x, y), `side` wide, its corners rounded with `radius`, as one clockwise polygon."""
    points = []
    for cx, cy, start in ((x + side - radius, y + radius, -90), (x + side - radius, y + side - radius, 0),
                          (x + radius, y + side - radius, 90), (x + radius, y + radius, 180)):
        for k in range(steps + 1):
            a = math.radians(start + 90 * k / steps)
            points.append((cx + radius * math.cos(a), cy + radius * math.sin(a)))
    return points


def square_mark(out: bytearray, size: int, x: float, side: float, fill: str, mark: str) -> None:
    """Draw the round badge as a rounded square into `out`: a white square from (x, x), `side` wide, its corners a
    quarter of its side, with `fill` inside it a white ring's width in (the badge's ring, a fortieth of the frame),
    and from MARK_FROM pixels up the mark in white, centred, at the badge's mark size."""
    ring = max(1.0, size * 0.025)
    corner = side * 0.243
    blend(out, size, coverage([rounded_square(x, x, side, corner)], size, 1, 0, 0), (255, 255, 255))
    blend(out, size, coverage([rounded_square(x + ring, x + ring, side - 2 * ring, max(0.0, corner - ring))],
                              size, 1, 0, 0), hex_colour(fill))
    if size >= MARK_FROM:
        centre = x + side / 2
        box, path = MARKS[mark]
        bx, by, bw, bh = (float(v) for v in box.split())
        scale = side / 2 * 1.15 / max(bw, bh)
        left, top = centre - (bx + bw / 2) * scale, centre - (by + bh / 2) * scale
        blend(out, size, coverage(flatten_path(path), size, scale, left, top), (255, 255, 255))


def overlay_frame(size: int, rgba: bytearray, mark: str) -> bytearray:
    """`rgba` (a `size`-square frame) with an everyday link's mark in the bottom right: the campaign badge drawn as a
    rounded square. It takes the badge's place exactly (side the circle's diameter, the same margin, the same white
    ring and mark size), so the two kinds of link differ only in the shape of the corner mark."""
    out = bytearray(rgba)
    fill, drawn = OVERLAYS[mark]
    side = size * 0.48
    square_mark(out, size, size - side - max(0.25, size * 0.01), side, fill, drawn)
    return out


def write_atomic(target: Path, data: bytes) -> None:
    target.parent.mkdir(parents=True, exist_ok=True)
    temporary = target.with_name(target.name + f".{os.getpid()}.tmp")
    try:
        temporary.write_bytes(data)
        os.replace(temporary, target)
    except BaseException:
        temporary.unlink(missing_ok=True)   # a failed write leaves the old icon and no half-written file
        raise


def number_pill(out: bytearray, size: int, fill: str, mark: str) -> None:
    """The top-right number pill a lane shortcut carries (lanes 1 to 8, and 9 on the watcher's)."""
    radius = size * 0.20
    margin = max(0.25, size * 0.01)
    cx = size - radius - margin
    cy = radius + margin
    ring = max(1.0, size * 0.025)
    blend(out, size, coverage([circle(cx, cy, radius)], size, 1, 0, 0), (255, 255, 255))
    blend(out, size, coverage([circle(cx, cy, radius - ring)], size, 1, 0, 0), hex_colour(fill))
    if size >= MARK_FROM:
        box, path = MARKS[mark]
        bx, by, bw, bh = (float(v) for v in box.split())
        side = radius * 1.15
        scale = side / max(bw, bh)
        polys = flatten_path(path)
        left, top = cx - (bx + bw / 2) * scale, cy - (by + bh / 2) * scale
        blend(out, size, coverage(polys, size, scale, left, top), (255, 255, 255))


# The glyph each digit of a number pill draws: the lane digits, the watcher's 9, and the orchestrator's round O
# narrowed to a zero.
DIGIT_MARKS = {**{str(n): f"lane-{n}" for n in range(1, 9)}, "9": "digit-9", "0": "lane-o"}
ZERO_SQUASH = 0.78


def number_pill_digits(out: bytearray, size: int, fill: str, number: str) -> None:
    """A top-right number pill holding one or two digits side by side (lane 10 and the other projects' campaign
    links at 15 and 16, operator 2026-12-12), in the same ring and place as number_pill."""
    radius = size * 0.20
    margin = max(0.25, size * 0.01)
    cx = size - radius - margin
    cy = radius + margin
    ring = max(1.0, size * 0.025)
    blend(out, size, coverage([circle(cx, cy, radius)], size, 1, 0, 0), (255, 255, 255))
    blend(out, size, coverage([circle(cx, cy, radius - ring)], size, 1, 0, 0), hex_colour(fill))
    if size < MARK_FROM:
        return
    glyphs = []
    for d in number:
        box, path = MARKS[DIGIT_MARKS[d]]
        bx, by, bw, bh = (float(v) for v in box.split())
        squash = ZERO_SQUASH if d == "0" else 1.0
        ink = (bw + 2 * bx) * squash             # the glyph's own width: its box is centred with padding bx
        glyphs.append((flatten_path(path), squash, ink, bh))
    height = max(g[3] for g in glyphs)
    gap = height * 0.08
    total = sum(g[2] for g in glyphs) + gap * (len(glyphs) - 1)
    scale = min(radius * 0.95 / height, radius * 1.22 / total)
    x = cx - total * scale / 2
    top = cy - height * scale / 2
    for polys, squash, ink, _ in glyphs:
        moved = [[(px * squash * scale + x, py * scale + top) for px, py in poly] for poly in polys]
        blend(out, size, coverage(moved, size, 1, 0, 0), (255, 255, 255))
        x += (ink + gap) * scale


def number(source: Path, runner: str, digits: str, target: Path) -> None:
    """`source` (a campaign icon that already carries its runner badge) with a number pill in the runner's colour."""
    frames = base_frames(source)
    out = []
    for size in SIZES:
        frame = bytearray(frame_at(frames, size))
        number_pill_digits(frame, size, RUNNERS[runner][0], digits)
        out.append((size, write_png(size, size, frame)))
    write_atomic(target, pack_ico(out))


def lane_badge_frame(size: int, rgba: bytearray, lane: str, runner: str = "agy") -> bytearray:
    """`rgba` with the lane's runner badge (Gemini for the agy lanes, a helper lane's job mark instead; the
    orchestrator's follows main's engine) in the bottom right and the distinct lane pill in the top right."""
    fill, mark = LANES[lane]
    if lane in HELPER_JOBS:
        out = badge_frame(size, rgba, RUNNERS["agy"][0], HELPER_JOBS[lane])
        number_pill(out, size, fill, mark)
        return out
    out = badge_frame(size, rgba, *RUNNERS[runner])
    radius = size * 0.20
    margin = max(0.25, size * 0.01)
    cx = size - radius - margin
    cy = radius + margin
    ring = max(1.0, size * 0.025)
    blend(out, size, coverage([circle(cx, cy, radius)], size, 1, 0, 0), (255, 255, 255))
    blend(out, size, coverage([circle(cx, cy, radius - ring)], size, 1, 0, 0), hex_colour(fill))
    if size >= MARK_FROM:
        box, path = MARKS[mark]
        bx, by, bw, bh = (float(v) for v in box.split())
        side = radius * 1.15
        scale = side / max(bw, bh)
        polys = flatten_path(path)
        left, top = cx - (bx + bw / 2) * scale, cy - (by + bh / 2) * scale
        blend(out, size, coverage(polys, size, scale, left, top), (255, 255, 255))
    return out


def badge(source: Path, runner: str, target: Path) -> None:
    fill, mark = BADGES[runner]
    frames = base_frames(source)
    if runner == "watcher":
        out = [(size, write_png(size, size, radar_badge_frame(size, frame_at(frames, size)))) for size in SIZES]
    else:
        out = [(size, write_png(size, size, badge_frame(size, frame_at(frames, size), fill, mark)))
               for size in SIZES]
    write_atomic(target, pack_ico(out))


def lane_badge(source: Path, lane: str, target: Path, runner: str = "agy") -> None:
    frames = base_frames(source)
    out = [(size, write_png(size, size, lane_badge_frame(size, frame_at(frames, size), lane, runner)))
           for size in SIZES]
    write_atomic(target, pack_ico(out))


def overlay(source: Path, mark: str, target: Path) -> None:
    frames = base_frames(source)
    out = [(size, write_png(size, size, overlay_frame(size, frame_at(frames, size), mark))) for size in SIZES]
    write_atomic(target, pack_ico(out))


def build_frames(large: Path, small: Path, target: Path) -> None:
    big, little = read_png(large.read_bytes()), read_png(small.read_bytes())
    out = []
    for size in SIZES:
        width, height, rgba = little if size <= SMALL_UP_TO else big
        out.append((size, write_png(size, size, resize(width, height, rgba, size))))
    write_atomic(target, pack_ico(out))


def main(argv: list[str]) -> int:
    try:
        if len(argv) == 4 and argv[0] == "badge" and argv[2] in BADGES:
            badge(Path(argv[1]), argv[2], Path(argv[3]))
            return 0
        if len(argv) in (4, 5) and argv[0] == "lane-badge" and argv[2] in LANES \
                and (len(argv) == 4 or argv[4] in ("claude", "agy")):
            lane_badge(Path(argv[1]), argv[2], Path(argv[3]), argv[4] if len(argv) == 5 else "agy")
            return 0
        if len(argv) == 5 and argv[0] == "number" and argv[2] in RUNNERS and argv[3].isdigit() \
                and 1 <= int(argv[3]) <= 99 and argv[3] == str(int(argv[3])):
            number(Path(argv[1]), argv[2], argv[3], Path(argv[4]))
            return 0
        if len(argv) == 4 and argv[0] == "overlay" and argv[2] in OVERLAYS and argv[3].lower().endswith(".ico"):
            overlay(Path(argv[1]), argv[2], Path(argv[3]))
            return 0
        if len(argv) == 4 and argv[0] == "frames":
            build_frames(Path(argv[1]), Path(argv[2]), Path(argv[3]))
            return 0
    except (OSError, ValueError, KeyError) as exc:
        print(f"campaign-icon: {exc}", file=sys.stderr)
        return 1
    print(USAGE, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
