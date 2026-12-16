// Décodeur Platinum ADPCM (Wwise 0x8311), adapté de vgmstream (licence ISC).
#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace hos {

// Décode des blocs Wwise Platinum ADPCM entrelacés par canal (chaque canal occupe frame_size octets
// par bloc, soit 36 octets pour 64 échantillons). Produit des échantillons flottants dans [-1, 1]
// entrelacés par trame et retourne le nombre de trames décodées.
size_t ptadpcm_decode(const uint8_t* data, size_t data_size, int channels, size_t frame_size,
                      size_t max_frames, std::vector<float>& out);

}  // namespace hos
