//
// Created by Giuseppe Francione on 24/12/26.
//

/**
 * @file id3v2_edit.hpp
 * @brief Changes the pictures and the padding of an ID3v2 tag, or drops everything else, every other byte staying as it is.
 */
#ifndef CHISEL_ID3V2_EDIT_HPP
#define CHISEL_ID3V2_EDIT_HPP

#include <cstddef>
#include <filesystem>
#include <vector>

namespace chisel::id3v2 {

/**
 * @brief Whether replace_pictures() can follow the file's ID3v2 tag and finds in it the pictures TagLib does.
 * @param file File to look at.
 * @param count How many pictures TagLib reads from its tag.
 */
bool can_replace_pictures(const std::filesystem::path& file, std::size_t count);

/**
 * @brief Puts new pictures in place of the ones in a file's ID3v2 tag, and cuts the tag's padding.
 *
 * @details TagLib writes the whole tag again: it drops the frames ID3v2.3 doesn't define, shortens dates and pads
 * the tag up to its old size. Here only the pictures and the sizes around them change. The tag is the one in front
 * of the file (MP3, AAC, TrueAudio), in a chunk (WAV, AIFF, DSDIFF) or at its end (DSF).
 * @param file File to change in place.
 * @param pictures The new pictures, one for each that TagLib reads from the tag, in the same order. A picture whose
 *        file is empty stays as it is.
 * @return false if the file is left as it is, because its tag can't be followed frame by frame or a size around it is wrong.
 * @throws std::runtime_error if the file can't be written.
 */
bool replace_pictures(const std::filesystem::path& file, const std::vector<std::filesystem::path>& pictures);

/**
 * @brief Cuts the zero padding at the end of the ID3v2 tag in front of a file, if there is one.
 * @throws std::runtime_error if the file can't be written.
 */
void trim_padding(const std::filesystem::path& file);

/**
 * @brief Drops everything but the pictures from the ID3v2 tags in front of a file, and the tags without any.
 *
 * @details The pictures stay byte for byte, TagLib doesn't see all of them. A tag that can't be followed frame by
 * frame goes when nothing in it looks like a picture and stays whole otherwise.
 * @return false if such a tag stayed.
 * @throws std::runtime_error if the file can't be written.
 */
bool keep_only_pictures(const std::filesystem::path& file);

} // namespace chisel::id3v2

#endif // CHISEL_ID3V2_EDIT_HPP
