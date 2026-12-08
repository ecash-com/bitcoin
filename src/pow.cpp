// Copyright (c) 2009-2010 Satoshi Nakamoto
// Copyright (c) 2009-present The Bitcoin Core developers
// Distributed under the MIT software license, see the accompanying
// file COPYING or http://www.opensource.org/licenses/mit-license.php.

#include <pow.h>

#include <arith_uint256.h>
#include <chain.h>
#include <primitives/block.h>
#include <uint256.h>
#include <util/check.h>

#include <algorithm>
#include <limits>

// Bitcoin Cash aserti3-2d: https://reference.cash/protocol/forks/2020-11-15-asert
uint32_t CalculateASERTTarget(uint32_t anchor_bits, int64_t time_diff, int64_t height_diff, const Consensus::Params& params)
{
    const auto anchor = DeriveTarget(anchor_bits, params.powLimit);
    if (!anchor || height_diff < 0 || height_diff > std::numeric_limits<int>::max()) return 0;

    constexpr int64_t half_life{2 * 24 * 60 * 60};
    constexpr int64_t radix{1 << 16};
    const int64_t expected = params.nPowTargetSpacing * (height_diff + 1);
    const arith_uint256 limit = UintToArith256(params.powLimit);
    // Beyond 256 half-lives every positive 256-bit anchor reaches the same bound.
    if (time_diff >= expected + 256 * half_life) return limit.GetCompact();
    if (time_diff <= expected - 256 * half_life) return arith_uint256{1}.GetCompact();

    // Division truncates toward zero; the signed shift then floors the integer part.
    const int64_t exponent = (time_diff - expected) * radix / half_life;
    const uint64_t frac = static_cast<uint16_t>(exponent);
    const uint64_t factor = radix + ((195766423245049ULL * frac + 971821376ULL * frac * frac +
                                     5127ULL * frac * frac * frac + (1ULL << 47)) >> 48);

    // Compact targets have at most 23 significant bits. Set aside the trailing
    // zeros so the exact mantissa product fits even for large network limits.
    const int anchor_shift = std::max(0, static_cast<int>(anchor->bits()) - 23);
    const uint64_t mantissa = (*anchor >> anchor_shift).GetLow64();
    arith_uint256 target{mantissa * factor};
    const int shift = static_cast<int>(exponent >> 16) + anchor_shift - 16;
    if (shift < 0) {
        target >>= -shift;
    } else {
        if (shift >= 256 || target > (limit >> shift)) return limit.GetCompact();
        target <<= shift;
    }
    return std::clamp(target, arith_uint256{1}, limit).GetCompact();
}

static uint32_t GetNextASERTWorkRequired(const CBlockIndex& previous, const Consensus::Params& params)
{
    const auto* anchor = previous.GetAncestor(*params.ecash_asert_height - 1);
    if (!anchor || !anchor->pprev) return 0;
    return CalculateASERTTarget(anchor->nBits, previous.GetBlockTime() - anchor->pprev->GetBlockTime(),
                                previous.nHeight - anchor->nHeight, params);
}

unsigned int GetNextWorkRequired(const CBlockIndex* pindexLast, const CBlockHeader *pblock, const Consensus::Params& params)
{
    assert(pindexLast != nullptr);
    if (params.EcashAsertActive(int64_t{pindexLast->nHeight} + 1)) return GetNextASERTWorkRequired(*pindexLast, params);
    unsigned int nProofOfWorkLimit = UintToArith256(params.powLimit).GetCompact();
    const int64_t interval = params.DifficultyAdjustmentInterval(pindexLast->nHeight + 1);

    // Only change once per difficulty adjustment interval
    if ((pindexLast->nHeight+1) % interval != 0)
    {
        if (params.fPowAllowMinDifficultyBlocks)
        {
            // Special difficulty rule for testnet:
            // If the new block's timestamp is more than 2* 10 minutes
            // then it MUST be a min-difficulty block.
            if (pblock->GetBlockTime() > pindexLast->GetBlockTime() + params.nPowTargetSpacing*2)
                return nProofOfWorkLimit;
            else
            {
                // Return the last non-special-min-difficulty-rules-block
                const CBlockIndex* pindex = pindexLast;
                while (pindex->pprev && pindex->nHeight % interval != 0 && pindex->nBits == nProofOfWorkLimit)
                    pindex = pindex->pprev;
                return pindex->nBits;
            }
        }
        return pindexLast->nBits;
    }

    // Measure the time between the first and last blocks of the period.
    int nHeightFirst = pindexLast->nHeight - (interval-1);
    if (params.EcashHeight > 0 && pindexLast->nHeight + 1 > params.EcashHeight) {
        // Share the previous window's endpoint, without reaching before the fork.
        nHeightFirst = std::max(nHeightFirst - 1, params.EcashHeight);
    }
    assert(nHeightFirst >= 0);
    const CBlockIndex* pindexFirst = pindexLast->GetAncestor(nHeightFirst);
    assert(pindexFirst);

    return CalculateNextWorkRequired(pindexLast, pindexFirst->GetBlockTime(), params);
}

unsigned int CalculateNextWorkRequired(const CBlockIndex* pindexLast, int64_t nFirstBlockTime, const Consensus::Params& params)
{
    if (params.EcashAsertActive(int64_t{pindexLast->nHeight} + 1)) return GetNextASERTWorkRequired(*pindexLast, params);
    if (params.fPowNoRetargeting)
        return pindexLast->nBits;

    const bool ecash_daa = params.EcashHeight > 0 && pindexLast->nHeight + 1 >= params.EcashHeight;
    const int64_t target_timespan = ecash_daa ? params.DifficultyAdjustmentInterval(pindexLast->nHeight + 1) * params.nPowTargetSpacing : params.nPowTargetTimespan;

    // Limit adjustment step
    int64_t nActualTimespan = pindexLast->GetBlockTime() - nFirstBlockTime;
    if (nActualTimespan < target_timespan/4)
        nActualTimespan = target_timespan/4;
    if (nActualTimespan > target_timespan*4)
        nActualTimespan = target_timespan*4;

    // Retarget
    const arith_uint256 bnPowLimit = UintToArith256(params.powLimit);
    arith_uint256 bnNew;

    // Special difficulty rule for Testnet4
    if (params.enforce_BIP94) {
        // Here we use the first block of the difficulty period. This way
        // the real difficulty is always preserved in the first block as
        // it is not allowed to use the min-difficulty exception.
        int nHeightFirst = pindexLast->nHeight - (params.DifficultyAdjustmentInterval(pindexLast->nHeight + 1)-1);
        const CBlockIndex* pindexFirst = pindexLast->GetAncestor(nHeightFirst);
        bnNew.SetCompact(pindexFirst->nBits);
    } else {
        bnNew.SetCompact(pindexLast->nBits);
    }

    if (ecash_daa) {
        // Target = (6 * old target + measured target) / 7.
        bnNew *= 6 * target_timespan + nActualTimespan;
        bnNew /= 7 * target_timespan;
    } else {
        bnNew *= nActualTimespan;
        bnNew /= target_timespan;
    }

    // eCash fork activation difficulty reset
    if (pindexLast->nHeight + 1 == params.EcashHeight)
        bnNew.SetCompact(params.EcashForkBits);

    if (bnNew > bnPowLimit)
        bnNew = bnPowLimit;

    return bnNew.GetCompact();
}

// Check that on difficulty adjustments, the new difficulty does not increase
// or decrease beyond the permitted limits.
bool PermittedDifficultyTransition(const Consensus::Params& params, int64_t height, uint32_t old_nbits, uint32_t new_nbits)
{
    if (params.EcashAsertActive(height)) return false; // The ASERT verifier needs branch history.
    if (params.fPowAllowMinDifficultyBlocks) return true;
    if (params.EcashHeight > 0 && height == params.EcashHeight) return new_nbits == params.EcashForkBits;

    if (height % params.DifficultyAdjustmentInterval(height) == 0) {
        const bool ecash_daa = params.EcashHeight > 0 && height >= params.EcashHeight;
        const int64_t target_timespan = ecash_daa ? params.DifficultyAdjustmentInterval(height) * params.nPowTargetSpacing : params.nPowTargetTimespan;
        int64_t smallest_timespan = target_timespan/4;
        int64_t largest_timespan = target_timespan*4;

        const arith_uint256 pow_limit = UintToArith256(params.powLimit);
        arith_uint256 observed_new_target;
        observed_new_target.SetCompact(new_nbits);

        // Calculate the largest difficulty value possible:
        arith_uint256 largest_difficulty_target;
        largest_difficulty_target.SetCompact(old_nbits);
        largest_difficulty_target *= ecash_daa ? 6 * target_timespan + largest_timespan : largest_timespan;
        largest_difficulty_target /= ecash_daa ? 7 * target_timespan : target_timespan;

        if (largest_difficulty_target > pow_limit) {
            largest_difficulty_target = pow_limit;
        }

        // Round and then compare this new calculated value to what is
        // observed.
        arith_uint256 maximum_new_target;
        maximum_new_target.SetCompact(largest_difficulty_target.GetCompact());
        if (maximum_new_target < observed_new_target) return false;

        // Calculate the smallest difficulty value possible:
        arith_uint256 smallest_difficulty_target;
        smallest_difficulty_target.SetCompact(old_nbits);
        smallest_difficulty_target *= ecash_daa ? 6 * target_timespan + smallest_timespan : smallest_timespan;
        smallest_difficulty_target /= ecash_daa ? 7 * target_timespan : target_timespan;

        if (smallest_difficulty_target > pow_limit) {
            smallest_difficulty_target = pow_limit;
        }

        // Round and then compare this new calculated value to what is
        // observed.
        arith_uint256 minimum_new_target;
        minimum_new_target.SetCompact(smallest_difficulty_target.GetCompact());
        if (minimum_new_target > observed_new_target) return false;
    } else if (old_nbits != new_nbits) {
        return false;
    }
    return true;
}

// Bypasses the actual proof of work check during fuzz testing with a simplified validation checking whether
// the most significant bit of the last byte of the hash is set.
bool CheckProofOfWork(uint256 hash, unsigned int nBits, const Consensus::Params& params)
{
    if (EnableFuzzDeterminism()) return (hash.data()[31] & 0x80) == 0;
    return CheckProofOfWorkImpl(hash, nBits, params);
}

std::optional<arith_uint256> DeriveTarget(unsigned int nBits, const uint256 pow_limit)
{
    bool fNegative;
    bool fOverflow;
    arith_uint256 bnTarget;

    bnTarget.SetCompact(nBits, &fNegative, &fOverflow);

    // Check range
    if (fNegative || bnTarget == 0 || fOverflow || bnTarget > UintToArith256(pow_limit))
        return {};

    return bnTarget;
}

bool CheckProofOfWorkImpl(uint256 hash, unsigned int nBits, const Consensus::Params& params)
{
    auto bnTarget{DeriveTarget(nBits, params.powLimit)};
    if (!bnTarget) return false;

    // Check proof of work matches claimed amount
    if (UintToArith256(hash) > bnTarget)
        return false;

    return true;
}
