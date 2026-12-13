package com.breathinghouse.homeapi.history;

import java.util.List;

public record EnvironmentTrendResponse(
        int bucketSeconds,
        List<EnvironmentTrendPoint> items
) {
}
