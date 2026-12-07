// dyld version sets -> the iOS version each starts at, (major << 16) | (minor << 8) | patch.
// Copied from the ios-browser-lab's libsystem/version-sets.js, whose provenance is:
//   Through 0x07e80600: AvailabilityVersions-151-patch availability.dsl (commit c9b173eee041bf919f7dc8ebbef1ba537cc22900, APSL-2.0).
//   Later sets: tools/version-sets-measured.txt, measured on macOS 27.2.1 dyld (public answers) by tools/measure-version-sets.sh.
static const struct { uint32_t set, ios; } VERSION_SETS[] = {
  { 0x07db0901, 0x050000 },   // fall_2011: iOS 5.0
  { 0x07dc0901, 0x060000 },   // fall_2012: iOS 6.0
  { 0x07dd0901, 0x070000 },   // fall_2013: iOS 7.0
  { 0x07de0901, 0x080000 },   // fall_2014: iOS 8.0
  { 0x07df0901, 0x090000 },   // fall_2015: iOS 9.0
  { 0x07e00901, 0x0a0000 },   // fall_2016: iOS 10.0
  { 0x07e10901, 0x0b0000 },   // fall_2017: iOS 11.0
  { 0x07e11201, 0x0b0200 },   // winter_2017: iOS 11.2
  { 0x07e20301, 0x0b0300 },   // spring_2018: iOS 11.3
  { 0x07e20901, 0x0c0000 },   // fall_2018: iOS 12.0
  { 0x07e21015, 0x0c0100 },   // late_fall_2018: iOS 12.1
  { 0x07e30301, 0x0c0200 },   // spring_2019: iOS 12.2
  { 0x07e30601, 0x0c0300 },   // summer_2019: iOS 12.3
  { 0x07e30715, 0x0c0400 },   // late_summer_2019: iOS 12.4
  { 0x07e30901, 0x0d0000 },   // fall_2019: iOS 13.0
  { 0x07e30902, 0x0d0100 },   // autumn_2019: iOS 13.1
  { 0x07e31015, 0x0d0200 },   // late_fall_2019: iOS 13.2
  { 0x07e31201, 0x0d0300 },   // winter_2019: iOS 13.3
  { 0x07e40301, 0x0d0400 },   // spring_2020: iOS 13.4
  { 0x07e40415, 0x0d0500 },   // late_spring_2020: iOS 13.5
  { 0x07e40601, 0x0d0600 },   // summer_2020: iOS 13.6
  { 0x07e40715, 0x0d0700 },   // late_summer_2020: iOS 13.7
  { 0x07e40901, 0x0e0000 },   // fall_2020: iOS 14.0
  { 0x07e41015, 0x0e0200 },   // late_fall_2020: iOS 14.2
  { 0x07e41201, 0x0e0300 },   // winter_2020: iOS 14.3
  { 0x07e50301, 0x0e0500 },   // spring_2021: iOS 14.5
  { 0x07e50901, 0x0f0000 },   // fall_2021: iOS 15.0
  { 0x07e51015, 0x0f0100 },   // late_fall_2021: iOS 15.1
  { 0x07e51201, 0x0f0200 },   // winter_2021: iOS 15.2
  { 0x07e51215, 0x0f0300 },   // late_winter_2021: iOS 15.3
  { 0x07e60301, 0x0f0400 },   // spring_2022: iOS 15.4
  { 0x07e6040f, 0x0f0500 },   // late_spring_2022: iOS 15.5
  { 0x07e60601, 0x0f0600 },   // summer_2022: iOS 15.6
  { 0x07e60901, 0x100000 },   // fall_2022: iOS 16.0
  { 0x07e61015, 0x100100 },   // late_fall_2022: iOS 16.1
  { 0x07e62100, 0x100200 },   // 2022_SU_C: iOS 16.2
  { 0x07e62200, 0x100300 },   // 2022_SU_D: iOS 16.3
  { 0x07e62300, 0x100400 },   // 2022_SU_E: iOS 16.4
  { 0x07e62400, 0x100500 },   // 2022_SU_F: iOS 16.5
  { 0x07e62500, 0x100700 },   // 2022_SU_G: iOS 16.7
  { 0x07e70901, 0x110000 },   // fall_2023: iOS 17.0
  { 0x07e70c01, 0x110100 },   // 2023_SU_B: iOS 17.1
  { 0x07e70d01, 0x110200 },   // 2023_SU_C: iOS 17.2
  { 0x07e70e01, 0x110300 },   // 2023_SU_D: iOS 17.3
  { 0x07e70f01, 0x110400 },   // 2023_SU_E: iOS 17.4
  { 0x07e71001, 0x110500 },   // 2023_SU_F: iOS 17.5
  { 0x07e71101, 0x110700 },   // 2023_SU_G: iOS 17.7
  { 0x07e80000, 0x120000 },   // fall_2024: iOS 18.0
  { 0x07e80100, 0x120100 },   // 2024_SU_B: iOS 18.1
  { 0x07e80200, 0x120200 },   // 2024_SU_C: iOS 18.2
  { 0x07e80300, 0x120300 },   // 2024_SU_D: iOS 18.3
  { 0x07e80400, 0x120400 },   // 2024_SU_E: iOS 18.4
  { 0x07e80500, 0x120500 },   // 2024_SU_F: iOS 18.5
  { 0x07e80600, 0x120600 },   // 2024_SU_G: iOS 18.6
  { 0x07e90000, 0x130000 },   // set 2025.0.0: iOS 19.0 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07e90100, 0x1a0100 },   // set 2025.1.0: iOS 26.1 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07e90200, 0x1a0200 },   // set 2025.2.0: iOS 26.2 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07e90300, 0x1a0300 },   // set 2025.3.0: iOS 26.3 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07e90400, 0x1a0400 },   // set 2025.4.0: iOS 26.4 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07e90500, 0x1a0500 },   // set 2025.5.0: iOS 26.5 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07e90600, 0x1a0600 },   // set 2025.6.0: iOS 26.6 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07ea0000, 0x1b0000 },   // set 2026.0.0: iOS 27.0 (measured on macOS 27.2.1 dyld, public answers)
  { 0x07ea0200, 0x1b0200 },   // set 2026.2.0: iOS 27.2 (measured on macOS 27.2.1 dyld, public answers)
};
