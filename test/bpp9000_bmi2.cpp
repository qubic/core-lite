#define NO_UEFI

#include "gtest/gtest.h"

#include "../src/public_settings.h"
#include "../src/mining/score_bpp9000.h"
#include "../src/score.h"

#include <random>
#include <vector>

// Only x86-64 builds without AVX-512 and -mbmi2 choose at runtime.
#ifdef LITE_HAS_NATIVE_BMI2

namespace
{

constexpr unsigned int bmi2Bit = 1u << 8;

bool isFastIntel(unsigned int signature, unsigned int features, unsigned int maxLeaf = 7)
{
    return liteIsFastBmi2Cpu(maxLeaf, 0x756E6547u, 0x6C65746Eu, 0x49656E69u, signature, features);
}

bool isFastAmd(unsigned int signature, unsigned int features)
{
    return liteIsFastBmi2Cpu(0x10, 0x68747541u, 0x444D4163u, 0x69746E65u, signature, features);
}

// Selects the instructions or the software versions and puts the detected choice back.
struct Bmi2Choice
{
    const bool detected = liteFastBmi2;
    explicit Bmi2Choice(bool fast) { liteFastBmi2 = fast; }
    ~Bmi2Choice() { liteFastBmi2 = detected; }
};

}

TEST(TestBpp9000Bmi2, OnlyCpusWithFastInstructionsUseThem)
{
    EXPECT_TRUE(isFastIntel(0x000306C3, bmi2Bit));          // Haswell
    EXPECT_FALSE(isFastIntel(0x000306C3, 0));               // BMI2 hidden by a hypervisor
    EXPECT_FALSE(isFastIntel(0x000306C3, bmi2Bit, 6));      // no leaf 7

    EXPECT_FALSE(isFastAmd(0x00660F01, bmi2Bit));           // Excavator, family 15h
    EXPECT_FALSE(isFastAmd(0x00800F11, bmi2Bit));           // Zen, family 17h
    EXPECT_FALSE(isFastAmd(0x00870F10, bmi2Bit));           // Zen 2, family 17h
    EXPECT_TRUE(isFastAmd(0x00A20F10, bmi2Bit));            // Zen 3, family 19h
    EXPECT_TRUE(isFastAmd(0x00A60F12, bmi2Bit));            // Zen 4, family 19h
    EXPECT_TRUE(isFastAmd(0x00B40F40, bmi2Bit));            // Zen 5, family 1Ah
    EXPECT_FALSE(isFastAmd(0x00A20F10, 0));

    // "HygonGenuine", family 18h: Zen cores.
    EXPECT_FALSE(liteIsFastBmi2Cpu(0x0D, 0x6F677948u, 0x656E6975u, 0x6E65476Eu, 0x00900F02, bmi2Bit));
}

TEST(TestBpp9000Bmi2, InstructionsMatchSoftware)
{
    if (!liteFastBmi2)
    {
        GTEST_SKIP() << "this CPU uses the software versions";
    }

    std::mt19937_64 random(9000);
    constexpr unsigned long long words = 1031;
    std::vector<unsigned long long> v[3];
    for (auto& words3 : v)
    {
        for (unsigned long long i = 0; i < words; ++i)
        {
            words3.push_back(i == 0 ? 0 : i == 1 ? ~0ULL : random());
        }
    }
    std::vector<unsigned long long> native(3 * words), software(3 * words);
    {
        Bmi2Choice choice(true);
        score_engine::ScoreBpp9000T::lrsInterleave3(v[0].data(), v[1].data(), v[2].data(), native.data(), words);
    }
    {
        Bmi2Choice choice(false);
        score_engine::ScoreBpp9000T::lrsInterleave3(v[0].data(), v[1].data(), v[2].data(), software.data(), words);
    }
    EXPECT_EQ(native, software);

    for (unsigned int i = 0; i < 1000000; ++i)
    {
        const unsigned long long value = random();
        const unsigned long long mask = i == 0 ? 0 : i == 1 ? ~0ULL : (i % 3 == 0) ? random() & random() : (i % 3 == 1) ? random() | random() : random();
        unsigned long long nativeBits, softwareBits;
        {
            Bmi2Choice choice(true);
            nativeBits = _pext_u64(value, mask);
        }
        {
            Bmi2Choice choice(false);
            softwareBits = _pext_u64(value, mask);
        }
        ASSERT_EQ(nativeBits, softwareBits) << "value " << value << ", mask " << mask;
    }
}

#endif
