// Copyright 2017 The Chromium Authors
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE.chromium file.
//
// Upstream: chromium/src/ui/ozone/platform/drm/gpu/screen_manager.cc
//           chromium/src/ui/ozone/platform/drm/gpu/drm_gpu_display_manager.cc
// Revision: 7acd40ddefff49c9d36144999aafdbb674dbd07a

#include "backend/drm/drm_configuration_planner.h"

#include <algorithm>
#include <map>
#include <queue>
#include <set>

namespace cutefish::backend {
namespace {

bool assignRoute(size_t routeIndex, const std::vector<DrmRouteCandidate> &routes,
                 const std::vector<DrmCrtcCandidate> &crtcs, std::set<uint32_t> *usedCrtcs,
                 std::set<uint32_t> *usedPlanes, std::vector<DrmRouteAssignment> *result, int *skip)
{
    if (routeIndex == routes.size())
        return (*skip)-- == 0;

    const DrmRouteCandidate &route = routes[routeIndex];
    std::vector<const DrmCrtcCandidate *> choices;
    for (const DrmCrtcCandidate &crtc : crtcs) {
        if (crtc.index < 0 || crtc.index >= 32
            || !(route.possibleCrtcs & (uint32_t {1} << crtc.index))
            || usedCrtcs->contains(crtc.crtcId)) {
            continue;
        }
        choices.push_back(&crtc);
    }
    std::stable_sort(choices.begin(), choices.end(), [&](const auto *left, const auto *right) {
        return left->crtcId == route.currentCrtcId && right->crtcId != route.currentCrtcId;
    });

    for (const DrmCrtcCandidate *crtc : choices) {
        auto primaryPlanes = crtc->primaryPlanes;
        if (crtc->crtcId == route.currentCrtcId) {
            const auto current = std::find(primaryPlanes.begin(), primaryPlanes.end(),
                                           route.currentPrimaryPlaneId);
            if (current != primaryPlanes.end())
                std::rotate(primaryPlanes.begin(), current, current + 1);
        }
        for (uint32_t plane : primaryPlanes) {
            if (!plane || usedPlanes->contains(plane))
                continue;
            usedCrtcs->insert(crtc->crtcId);
            usedPlanes->insert(plane);
            result->push_back({route.connectorId, crtc->crtcId, crtc->index, plane});
            if (assignRoute(routeIndex + 1, routes, crtcs, usedCrtcs, usedPlanes, result, skip))
                return true;
            result->pop_back();
            usedPlanes->erase(plane);
            usedCrtcs->erase(crtc->crtcId);
        }
    }
    return false;
}

// A connector-to-CRTC-to-plane matching, with capacity one on each resource.
class RouteMatching
{
public:
    explicit RouteMatching(size_t nodes) : m_edges(nodes) {}

    size_t addNode()
    {
        m_edges.emplace_back();
        return m_edges.size() - 1;
    }

    void connect(size_t from, size_t to)
    {
        const size_t reverse = m_edges[to].size();
        m_edges[to].push_back({from, m_edges[from].size(), false});
        m_edges[from].push_back({to, reverse, true});
    }

    // Existing routes may be reassigned to different resources, but cannot
    // lose their match. Try preferred connectors before admitting new ones.
    bool extend(size_t connector, size_t sink)
    {
        const size_t unvisited = m_edges.size();
        std::vector<size_t> previous(m_edges.size(), unvisited);
        std::vector<size_t> incoming(m_edges.size());
        std::queue<size_t> candidates;
        candidates.push(connector);
        previous[connector] = connector;
        while (!candidates.empty() && previous[sink] == unvisited) {
            const size_t from = candidates.front();
            candidates.pop();
            for (size_t i = 0; i < m_edges[from].size(); ++i) {
                const Edge &edge = m_edges[from][i];
                if (!edge.available || previous[edge.to] != unvisited)
                    continue;
                previous[edge.to] = from;
                incoming[edge.to] = i;
                candidates.push(edge.to);
            }
        }
        if (previous[sink] == unvisited)
            return false;
        for (size_t to = sink; to != connector; to = previous[to]) {
            Edge &edge = m_edges[previous[to]][incoming[to]];
            edge.available = false;
            m_edges[to][edge.reverse].available = true;
        }
        return true;
    }

private:
    struct Edge {
        size_t to;
        size_t reverse;
        bool available;
    };
    std::vector<std::vector<Edge>> m_edges;
};

} // namespace

std::optional<std::vector<DrmRouteAssignment>>
DrmConfigurationPlanner::assign(const std::vector<DrmRouteCandidate> &routes,
                                const std::vector<DrmCrtcCandidate> &crtcs, int alternative)
{
    if (alternative < 0 || alternative >= 8)
        return std::nullopt;
    if (routes.empty())
        return alternative == 0 ? std::optional(std::vector<DrmRouteAssignment> {}) : std::nullopt;
    std::vector<DrmRouteAssignment> result;
    std::set<uint32_t> usedCrtcs;
    std::set<uint32_t> usedPlanes;
    if (!assignRoute(0, routes, crtcs, &usedCrtcs, &usedPlanes, &result, &alternative))
        return std::nullopt;
    return result;
}

std::optional<std::vector<DrmRouteAssignment>>
DrmConfigurationPlanner::assignAvailable(const std::vector<DrmRouteCandidate> &routes,
                                         const std::vector<DrmCrtcCandidate> &crtcs, int alternative)
{
    auto priority = routes;
    std::stable_sort(priority.begin(), priority.end(), [](const auto &left, const auto &right) {
        if (left.wasEnabled != right.wasEnabled)
            return left.wasEnabled;
        return left.currentCrtcId != 0 && right.currentCrtcId == 0;
    });

    RouteMatching matching(priority.size());
    const size_t sink = matching.addNode();
    std::map<uint32_t, size_t> planeNodes;
    for (const auto &crtc : crtcs) {
        if (crtc.index < 0 || crtc.index >= 32)
            continue;
        const size_t in = matching.addNode();
        const size_t out = matching.addNode();
        matching.connect(in, out);
        for (size_t route = 0; route < priority.size(); ++route) {
            if (priority[route].possibleCrtcs & (uint32_t {1} << crtc.index))
                matching.connect(route, in);
        }
        for (uint32_t plane : crtc.primaryPlanes) {
            if (!plane)
                continue;
            auto node = planeNodes.find(plane);
            if (node == planeNodes.end()) {
                node = planeNodes.emplace(plane, matching.addNode()).first;
                matching.connect(node->second, sink);
            }
            matching.connect(out, node->second);
        }
    }

    std::vector<DrmRouteCandidate> selected;
    for (size_t route = 0; route < priority.size(); ++route) {
        if (matching.extend(route, sink))
            selected.push_back(priority[route]);
    }
    // Reuse the exact route search for preferred CRTCs/planes and KMS fallback
    // alternatives. All selected connectors are jointly routable.
    return assign(selected, crtcs, alternative);
}

} // namespace cutefish::backend
