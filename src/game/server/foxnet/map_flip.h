// SPDX-FileCopyrightText: 2025-2026 qxdFox
// SPDX-License-Identifier: AGPL-3.0-or-later
#ifndef GAME_SERVER_FOXNET_MAP_FLIP_H
#define GAME_SERVER_FOXNET_MAP_FLIP_H

#include <cstddef>

/**
 * Creates an in-memory copy of a map with the requested axes flipped.
 *
 * The returned buffer must be freed with free(). No files are read or written.
 */
bool FoxNetFlipMapData(const void *pData, size_t Size, bool FlipX, bool FlipY, void **ppOutputData, size_t *pOutputSize);

#endif
