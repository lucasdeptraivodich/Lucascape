#pragma once

#include <string>

namespace velodesk {

/**
 * @brief Checks via top-level ISOBMFF box scan whether inputMp4Path is a fragmented MP4
 *        (contains moof fragments or mvex with empty moov sample tables) that Windows
 *        Media Foundation cannot decode directly from disk.
 */
[[nodiscard]] bool IsFragmentedMp4(const std::wstring& inputMp4Path) noexcept;

/**
 * @brief Losslessly remuxes a fragmented MP4 (ftyp + moov + moof/mdat fragments) into a
 *        standard non-fragmented MP4 (ftyp + moov + mdat) using streaming chunk copies.
 */
[[nodiscard]] bool DefragmentMp4Lossless(
    const std::wstring& inputMp4Path,
    const std::wstring& outputMp4Path,
    std::wstring* outError = nullptr);

}  // namespace velodesk
