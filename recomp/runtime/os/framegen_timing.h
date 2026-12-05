#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <deque>

namespace hos::framegen {

inline constexpr int max_outputs = 4;
inline constexpr int pair_slots = 3;
// Trois images pour laisser le compositeur libérer la précédente
// pendant que la suivante est préparée. Vulkan emploie zéro pour « sans plafond ».
inline uint32_t window_image_count(uint32_t minimum, uint32_t maximum, bool generation, bool spare = false) {
    const uint32_t wanted = std::max(minimum, generation ? (spare ? 4u : 3u) : 2u);
    return maximum ? std::min(wanted, maximum) : wanted;
}

struct Output {
    double t;
    int64_t due;
    bool real() const { return t == 1.0; }
};
struct Schedule {
    std::array<Output, max_outputs> outputs{};
    int count = 0;
    void add(double t, int64_t due) { outputs[count++] = {t, due}; }
};

struct Pair {
    Schedule schedule;
    uint64_t producer = 0, retired = 0;
    int next = 0;
    bool pending = false;
};

inline void release_front(Pair (&slots)[pair_slots], std::deque<int>& waiting) {
    slots[waiting.front()].pending = false;
    waiting.pop_front();
}

// Autorisé uniquement après l'écriture ET la dernière lecture du GPU.
inline int reserve_pair(const Pair (&slots)[pair_slots], uint64_t done) {
    for (int i = 0; i < pair_slots; ++i)
        if (!slots[i].pending && done >= std::max(slots[i].producer, slots[i].retired)) return i;
    return -1;
}

// Le fil d'affichage peut libérer le dernier emplacement pendant cette courte
// marge. Toutes les attentes rendent le verrou et partagent une échéance absolue.
template<class Clock, class Wait, class Reserve>
int wait_for_pair(int64_t period, Clock now, Wait wait_until, Reserve reserve) {
    const int64_t deadline = now() + std::min<int64_t>(period / 4, 4000000);
    for (;;) {
        const int64_t current = now();
        if (current >= deadline || !wait_until(std::min(deadline, current + 500000))) return -1;
        const int index = reserve();
        if (index >= 0) return index;
    }
}

struct PresentSample {
    double seconds = 0;
    uint64_t shown[2]{};
    double intervals_ms[2]{};

    double fps() const { return seconds > 0 ? (shown[0] + shown[1]) / seconds : 0; }
    double mean_interval(int kind) const {
        return intervals_ms[kind] / std::max<uint64_t>(1, shown[kind]);
    }
};

// Mesure les présentations acceptées. La cadence et l'historique de génération
// peuvent être remis à zéro sans interrompre cette mesure.
class PresentRate {
public:
    PresentSample note(bool real, int64_t now) {
        if (!last_ || now - last_ >= second) {
            first_ = last_ = now;
            last_kind_[0] = last_kind_[1] = 0;
            last_kind_[!real] = now;
            sample_ = {};
            fps_ = 0;
            return {};
        }
        last_ = now;
        const int kind = !real;
        ++sample_.shown[kind];
        if (last_kind_[kind]) sample_.intervals_ms[kind] += (now - last_kind_[kind]) / 1e6;
        last_kind_[kind] = now;
        if (now - first_ < second) return {};
        sample_.seconds = (now - first_) / 1e9;
        const auto complete = sample_;
        fps_ = complete.fps();
        first_ = now;
        sample_ = {};
        return complete;
    }

    double fps(int64_t now) const {
        return last_ && now - last_ < second ? fps_ : 0;
    }

private:
    static constexpr int64_t second = 1000000000;
    PresentSample sample_;
    int64_t first_ = 0, last_ = 0, last_kind_[2]{};
    double fps_ = 0;
};

inline bool expired(const Output& output, int64_t now, const Pair (&slots)[pair_slots],
                    const std::deque<int>& waiting, uint64_t done) {
    if (now - output.due <= 4000000) return false;
    if (!output.real()) return true;
    // Un travail en attente est normal en régime stable. Une image réelle
    // n'est obsolète que si une autre image réelle est prête ET déjà due.
    for (size_t i = 1; i < waiting.size(); ++i) {
        const auto& next = slots[waiting[i]];
        const auto& end = next.schedule.outputs[next.schedule.count - 1];
        if (end.real() && end.due <= now && next.producer <= done) return true;
    }
    return false;
}

// Réduire le travail lorsque les images calculées manquent leurs créneaux.
class GenerationBackoff {
public:
    bool direct(int64_t now) const { return now < until_; }
    // Le premier débordement passe une image en direct. Deux débordements
    // proches indiquent que le GPU ou l'écran n'absorbe plus la cadence.
    bool overloaded(int64_t now, int64_t period) {
        const bool repeated = last_full_ && now - last_full_ <= 3 * period;
        last_full_ = now;
        if (repeated) pause(now, 100000000);
        return repeated;
    }
    bool missed(int64_t now) {
        if (direct(now) || ++misses_ < 4) return false;
        pause(now, 200000000);
        return true;
    }
    void generated() { misses_ = 0; }

private:
    void pause(int64_t now, int64_t duration) {
        until_ = now + duration;
        misses_ = 0;
    }

    int misses_ = 0;
    int64_t until_ = 0, last_full_ = 0;
};

inline int auto_capacity(double hz) {
    return static_cast<int>(std::clamp(std::ceil(hz / 30.0), 2.0, 4.0));
}

// Préparer l'image suivante pendant le créneau précédent sans décaler la
// présentation elle-même. Plafonner l'avance à un créneau de 120 Hz.
inline int64_t copy_lead(int mode, int game_hz, double display_hz) {
    const double target_hz = mode == 1 ? display_hz : mode * game_hz;
    return std::llround(std::clamp(1e9 / target_hz, 500000.0, 8333333.0));
}

// Tous les instants sont sur la même horloge monotone, en ns.
class Timing {
public:
    void reset() { *this = {}; }

    Schedule next(int mode, int64_t now, int64_t initial_period, double hz, bool continuous,
                  int64_t virtual_vblank = 0) {
        Schedule batch;
        if (!mode) {
            batch.add(1, now);
            return batch;
        }
        if (!(hz > 0)) hz = 60;
        // Le jeu peut rendre plusieurs images avant son écran virtuel.
        // Ne pas cumuler cette avance avec toute la latence du pacer hôte.
        virtual_vblank = std::min(virtual_vblank, now + initial_period);
        if (mode == 1) now = std::max(now, virtual_vblank);
        const int64_t delta = now - previous_;
        const bool reset = !previous_ || !continuous || delta <= 0 || delta > 100000000 || hz != hz_;
        const int64_t last = previous_;
        previous_ = now;
        hz_ = hz;
        if (reset) {
            period_ = initial_period;
            end_ = std::max(now, virtual_vblank) + period_;
            slot_ = now;
            batch.add(1, end_);
            return batch;
        }
        period_ += (delta - period_) / 8;
        if (mode >= 2) {
            const int64_t step = period_ / mode;
            const int64_t target = std::max(now, virtual_vblank) + period_;
            const int64_t first = end_ + step;
            // Le déphasage se corrige graduellement lorsque la cadence est stable.
            const int64_t nominal = end_ + period_;
            end_ = std::max({first + (mode - 1) * step / 2, nominal + (target - nominal) / 8,
                             now + (mode - 1) * step});
            for (int i = 1; i <= mode; ++i)
                batch.add(double(i) / mode, end_ - (mode - i) * step);
            return batch;
        }

        const int cap = auto_capacity(hz);
        const auto refresh = std::llround(1e9 / hz);
        // À la limite du multiplicateur, garder des créneaux espacés sur l'intervalle.
        const int64_t step = std::max<int64_t>(refresh, (period_ + cap / 2) / cap);
        if (slot_ <= last) slot_ += ((last - slot_) / step + 1) * step;
        const int64_t snap = refresh / 4;
        while (slot_ <= now + snap) {
            const bool endpoint = std::abs(slot_ - now) <= snap;
            const int64_t time = endpoint ? now : slot_;
            if (batch.count == cap) --batch.count;
            batch.add(endpoint ? 1.0 : double(time - last) / delta, time + period_);
            slot_ += step + (endpoint ? (now - slot_) / 8 : 0);
            if (endpoint) break;
        }
        // Même lorsque la phase du moniteur s'écarte du vblank invité,
        // réserver la dernière sortie à l'image réelle. Si le moniteur
        // est plus lent que le jeu, seuls les créneaux disponibles comptent.
        if (batch.count) {
            if (period_ < refresh - refresh / 50) {
                batch.outputs[0] = batch.outputs[batch.count - 1];
                batch.count = 1;
            }
            batch.outputs[batch.count - 1].t = 1;
        } else if (period_ >= refresh - refresh / 50) {
            batch.add(1, now + period_);
            slot_ = now + step;
        }
        for (int i = 0; i < batch.count; ++i) {
            auto& out = batch.outputs[i];
            out.due = std::max(out.due, end_ + 1);
            end_ = out.due;
        }
        return batch;
    }

private:
    int64_t previous_ = 0, period_ = 0, end_ = 0, slot_ = 0;
    double hz_ = 0;
};

}  // namespace hos::framegen
