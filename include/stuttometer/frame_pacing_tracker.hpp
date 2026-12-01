#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <vector>

namespace stuttometer {

enum class FrameTriggerMode {
    STATIC_ONLY,
    DYNAMIC_ONLY,
    HYBRID,
};

enum class TriggerReason {
    NONE,
    STATIC_THRESHOLD,
    RELATIVE_SPIKE,
};

enum class CandidateOutcome {
    STABLE,
    SEEDED,
    RESET,
    STALLED,
};

struct PacingStats {
    double baseline_avg_ms = 0.0;
    double baseline_fps = 0.0;
    double spike_ratio = 1.0;
    double effective_mean_ms = 0.0;
    TriggerReason reason = TriggerReason::NONE;
    bool is_stutter = false;
};

struct FramePacingTracker {
    // --- Configuration ---
    double static_threshold_ms = 33.33;
    double spike_multiplier = 1.5;
    double min_spike_delta_ms = 2.0;
    uint32_t candidate_min_samples = 4;
    double streaming_sigma = 0.1; // Hysteresis for baseline promotion

    // --- State ---
    std::vector<double> samples;
    std::vector<double> candidates;
    uint32_t sample_count = 0;

    // --- Internal Helpers ---
    double calculate_mean_ms(const std::vector<double>& s) const {
        if (s.empty()) return 0.0;
        double sum = 0.0;
        for (double v : s) sum += v;
        return sum / s.size();
    }

    double resolve_candidate_mean_ms(const std::vector<double>& c) const {
        if (c.empty()) return 0.0;
        double sum = 0.0;
        for (double v : c) sum += v;
        return sum / c.size();
    }

    CandidateOutcome process_cadence_candidate(double dur_ms, double baseline_mean_ms) {
        if (candidates.empty()) {
            candidates.push_back(dur_ms);
            return CandidateOutcome::SEEDED;
        }

        double cand_mean = resolve_candidate_mean_ms(candidates);
        double diff = std::abs(dur_ms - cand_mean);

        // If the new sample is too far from the current candidate mean, 
        // the candidate sequence is broken.
        if (diff > (cand_mean * 0.2)) {
            candidates.clear();
            candidates.push_back(dur_ms);
            return CandidateOutcome::SEEDED;
        }

        candidates.push_back(dur_ms);

        if (candidates.size() >= candidate_min_samples) {
            double new_mean = resolve_candidate_mean_ms(candidates);
            
            // Promotion Logic: Only promote if the new mean is significantly 
            // different from the baseline (hysteresis).
            if (std::abs(new_mean - baseline_mean_ms) > (baseline_mean_ms * streaming_sigma)) {
                samples = candidates;
                return CandidateOutcome::STABLE;
            }
            
            // If it's stable but not different enough to promote, we've 
            // reached a steady state that matches the baseline.
            return CandidateOutcome::STABLE;
        }

        return CandidateOutcome::STALLED;
    }

    PacingStats evaluate_frame_pacing(double dur_ms, FrameTriggerMode mode) {
        PacingStats res;
        bool is_warmup_stall = false;
        bool static_trigger = false;

        // 1. Warmup Phase (Samples 0-3)
        if (sample_count < 4) {
            samples.push_back(dur_ms);
            sample_count++;
            return res;
        }

        // 2. Static Threshold Evaluation
        double effective_static_threshold_ms = static_threshold_ms;
        if (mode == FrameTriggerMode::HYBRID || mode == FrameTriggerMode::DYNAMIC_ONLY) {
            double mean_ms = calculate_mean_ms(samples);
            if (mean_ms > 0.0) {
                effective_static_threshold_ms = std::max(static_threshold_ms, mean_ms * 1.2);
            }
        }

        if (dur_ms >= effective_static_threshold_ms) {
            if (sample_count >= 4 && sample_count <= 7) {
                // Late warmup: baseline has [4, 7] samples.
                // Only trigger if it's also a spike relative to the current mean.
                double mean_ms = calculate_mean_ms(samples);
                if ((dur_ms - mean_ms) >= min_spike_delta_ms) {
                    is_warmup_stall = true;
                    static_trigger = true;
                }
            } else {
                // Full operation: static threshold is a hard trigger.
                static_trigger = true;
            }
        }

        // 3. Dynamic/Relative Evaluation
        const double mean_ms = calculate_mean_ms(samples);
        res.baseline_avg_ms = mean_ms;
        res.baseline_fps = (mean_ms > 0.0) ? (1000.0 / mean_ms) : 0.0;
        
        const double effective_mean_for_spike = (candidates.size() > 0) 
            ? resolve_candidate_mean_ms(candidates) 
            : mean_ms;
        res.spike_ratio = (effective_mean_for_spike > 0.0) ? (dur_ms / effective_mean_for_spike) : 1.0;
        res.effective_mean_ms = (candidates.size() >= 2) ? resolve_candidate_mean_ms(candidates) : mean_ms;

        if (mode == FrameTriggerMode::HYBRID || mode == FrameTriggerMode::DYNAMIC_ONLY) {
            if (res.spike_ratio >= spike_multiplier && (dur_ms - effective_mean_for_spike) >= min_spike_delta_ms) {
                CandidateOutcome outcome = process_cadence_candidate(dur_ms, mean_ms);
                
                switch (outcome) {
                    case CandidateOutcome::STABLE:
                        res.is_stutter = false;
                        res.reason = TriggerReason::NONE;
                        break;
                    case CandidateOutcome::SEEDED:
                        res.is_stutter = false;
                        res.reason = TriggerReason::NONE;
                        break;
                    case CandidateOutcome::RESET:
                    case CandidateOutcome::STALLED:
                    default:
                        res.is_stutter = true;
                        res.reason = TriggerReason::RELATIVE_SPIKE;
                        break;
                }
            } else {
                // Not a spike: still process candidates to allow baseline promotion
                process_cadence_candidate(dur_ms, mean_ms);
            }
        }

        // 4. Static Fallback (Hybrid Mode)
        if (mode == FrameTriggerMode::HYBRID && static_trigger) {
            CandidateOutcome outcome = process_cadence_candidate(dur_ms, mean_ms);
            switch (outcome) {
                case CandidateOutcome::STABLE:
                    res.is_stutter = false;
                    res.reason = TriggerReason::NONE;
                    break;
                case CandidateOutcome::SEEDED:
                    res.is_stutter = false;
                    res.reason = TriggerReason::NONE;
                    break;
                case CandidateOutcome::RESET:
                case CandidateOutcome::STALLED:
                default:
                    res.is_stutter = true;
                    res.reason = TriggerReason::STATIC_THRESHOLD;
                    break;
            }
        }

        // 5. Final State Update
        if (is_warmup_stall) {
            samples.push_back(dur_ms);
            sample_count++;
        } else if (res.is_stutter) {
            // Stutters are not added to the baseline to prevent drift.
        } else {
            // Stable frames are added to the baseline.
            samples.push_back(dur_ms);
            sample_count++;
            // Keep baseline window size manageable (e.g., last 64 samples)
            if (samples.size() > 64) {
                samples.erase(samples.begin());
            }
        }

        return res;
    }
};

} // namespace stuttometer
