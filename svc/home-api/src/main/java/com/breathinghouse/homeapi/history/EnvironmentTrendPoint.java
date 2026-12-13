package com.breathinghouse.homeapi.history;

import java.time.Instant;

/** One bucket of a room trend. Metrics are averages; null when the bucket had no samples. */
public record EnvironmentTrendPoint(
        Instant observedAt,
        Double temperature,
        Double humidity,
        Double co2
) {
}
