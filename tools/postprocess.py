# SPDX-License-Identifier: GPL-2.0
# Copyright (C) 2026 Artur Andrzejczak <andrzejczak.artur@gmail.com>
"""Results from the output tensors of the networks in raspberrypi/imx500-models.

  boxes()         object detection with the post-processing built in
  best_classes()  classification
  poses()         PoseNet
  tag_poses()     HigherHRNet
  class_map()     segmentation

Positions are fractions of the network input: 0 is its left or top edge, 1
its right or bottom edge.

poses() decodes the three PoseNet tensors by the method of PersonLab
(Papandreou et al., ECCV 2018). The layout of the tensors, the edges of the
skeleton and the clipping of the offsets follow posenet_decoder.cpp in
Sony's aitrios-rpi-application-module-library (Copyright 2022 Google LLC,
Apache-2.0).

tag_poses() groups the keypoint candidates of HigherHRNet by their tags, the
method of associative embedding (Newell et al., NIPS 2017). The layout of
the tensors, the order of the keypoints and the two thresholds follow
postprocess_highernet.py in Raspberry Pi's picamera2 (Copyright (c) 2021
Raspberry Pi, BSD-2-Clause). That file assigns candidates with the Hungarian
method. This one takes the pairs in the order of their cost.
"""
import heapq

import numpy as np

# COCO class names for the YOLO files. Those files carry no labels.
COCO = (
    "person", "bicycle", "car", "motorcycle", "airplane", "bus", "train", "truck", "boat",
    "traffic light", "fire hydrant", "stop sign", "parking meter", "bench", "bird", "cat", "dog",
    "horse", "sheep", "cow", "elephant", "bear", "zebra", "giraffe", "backpack", "umbrella",
    "handbag", "tie", "suitcase", "frisbee", "skis", "snowboard", "sports ball", "kite",
    "baseball bat", "baseball glove", "skateboard", "surfboard", "tennis racket", "bottle",
    "wine glass", "cup", "fork", "knife", "spoon", "bowl", "banana", "apple", "sandwich", "orange",
    "broccoli", "carrot", "hot dog", "pizza", "donut", "cake", "chair", "couch", "potted plant",
    "bed", "dining table", "toilet", "tv", "laptop", "mouse", "remote", "keyboard", "cell phone",
    "microwave", "oven", "toaster", "sink", "refrigerator", "book", "clock", "vase", "scissors",
    "teddy bear", "hair drier", "toothbrush")
# Pascal VOC class names for the DeepLabV3+ file. It carries no labels.
VOC = (
    "background", "aeroplane", "bicycle", "bird", "boat", "bottle", "bus", "car", "cat", "chair",
    "cow", "dining table", "dog", "horse", "motorbike", "person", "potted plant", "sheep", "sofa",
    "train", "tv")

KEYPOINTS = (
    "nose", "left eye", "right eye", "left ear", "right ear", "left shoulder", "right shoulder",
    "left elbow", "right elbow", "left wrist", "right wrist", "left hip", "right hip",
    "left knee", "right knee", "left ankle", "right ankle")
# Parent and child of each edge. The displacement tensor holds, for edge e,
# the row and column steps from parent to child in channels e and 16 + e and
# from child to parent in channels 32 + e and 48 + e.
EDGES = ((0, 1), (1, 3), (0, 2), (2, 4), (0, 5), (5, 7), (7, 9), (5, 11), (11, 13), (13, 15),
         (0, 6), (6, 8), (8, 10), (6, 12), (12, 14), (14, 16))
STRIDE = 16
NMS_RADIUS = 20 / STRIDE
REFINE_STEPS = 2
# Second poses of one person score below 0.12 in recordings, people 0.25 and
# more.
POSE_MIN = 0.2
# HigherHRNet: the order in which the keypoints join the poses, the rows and
# columns of the heat map its positions count in, the largest tag distance
# inside one person and the lowest score of a candidate.
TAG_ORDER = (0, 1, 2, 3, 4, 5, 6, 11, 12, 7, 8, 9, 10, 13, 14, 15, 16)
TAG_MAP = (144, 192)
TAG_MAX = 1.0
TAG_SCORE_MIN = 0.1
# One peak of the heat map comes as several candidates in neighbouring cells.
TAG_NMS = 3
# Poses of noise score 0.05 or less in recordings, people 0.27 and more.
TAG_POSE_MIN = 0.15
# Keypoints of noise score up to 0.25 in recordings.
TAG_KEYPOINT_MIN = 0.3


def boxes(outs, info, threshold, order=""):
    """Boxes as (label, score, class, (y0, x0, y1, x1)). The tensors are the
    boxes, their scores, their classes and the count."""
    if len(outs) < 3 or outs[0]["data"].shape[-1] != 4:
        return None
    b = outs[0]["data"].reshape(-1, 4).copy()
    scores = outs[1]["data"].reshape(-1)
    classes = outs[2]["data"].reshape(-1)
    cpu = info.get("cpu", {})
    if (order or cpu.get("bbox_order")) == "xy":
        b = b[:, [1, 0, 3, 2]]
    if cpu.get("bbox_normalization") or b.max() > 2:
        b /= np.array([info["size"][1], info["size"][0]] * 2, np.float32).clip(1)
    labels = info["labels"] or COCO
    found = []
    for box, score, cls in zip(b, scores, classes):
        if score >= threshold:
            k = int(cls)
            found.append((labels[k] if k < len(labels) else str(k), float(score), k, box))
    return found


def best_classes(outs, info, count=3):
    v = outs[0]["data"].reshape(-1)
    labels = info["labels"]
    if len(labels) == v.size + 1:
        labels = labels[1:]
    if info.get("cpu", {}).get("softmax"):
        e = np.exp(v - v.max())
        v = e / e.sum()
    order = np.argsort(v)[::-1][:count]
    return [(labels[k] if k < len(labels) else str(k), float(v[k])) for k in order]


def class_map(outs):
    """The class of each cell of the network input, as a 2-D array."""
    m = outs[0]["data"] if outs else None
    return m.astype(np.uint8) if m is not None and m.ndim == 2 else None


def _sample(t, y, x, channels):
    """t[y, x, channels] between the four cells around y, x."""
    y0, x0 = int(y), int(x)
    y1, x1 = min(y0 + 1, t.shape[0] - 1), min(x0 + 1, t.shape[1] - 1)
    fy, fx = y - y0, x - x0
    return ((1 - fy) * ((1 - fx) * t[y0, x0, channels] + fx * t[y0, x1, channels])
            + fy * ((1 - fx) * t[y1, x0, channels] + fx * t[y1, x1, channels]))


def _step(short, mid, y, x, channels, target):
    """Follow one edge of the skeleton from y, x to the keypoint target."""
    h, w = short.shape[:2]
    dy, dx = _sample(mid, y, x, channels)
    y, x = min(max(y + dy, 0.0), h - 1.0), min(max(x + dx, 0.0), w - 1.0)
    for _ in range(REFINE_STEPS):
        dy, dx = _sample(short, y, x, [target, 17 + target])
        y, x = min(max(y + dy, 0.0), h - 1.0), min(max(x + dx, 0.0), w - 1.0)
    return y, x


def poses(outs, threshold, limit=10):
    """Poses as (score, keypoints), keypoints as 17 rows of y, x and score.
    A pose starts at a keypoint with a score of threshold or more. Its score
    is the mean score of its 17 keypoints, without those that a better pose
    holds. A person with half of the keypoints in view scores about 0.4."""
    if len(outs) < 3:
        return None
    heat, short, mid = (o["data"] for o in outs[:3])
    if heat.ndim != 3 or (heat.shape[2], short.shape[2], mid.shape[2]) != (17, 34, 64):
        return None
    h, w = heat.shape[:2]
    score = 1 / (1 + np.exp(-np.clip(heat, -10, 10)))
    short = np.clip(short, -10, 10) / STRIDE
    mid = mid / STRIDE

    # a pose can start where a score is the largest of the 3x3 cells around it
    pad = np.pad(score, ((1, 1), (1, 1), (0, 0)))
    peak = score >= threshold
    for dy in range(3):
        for dx in range(3):
            peak &= score >= pad[dy:dy + h, dx:dx + w]
    ys, xs, ks = np.nonzero(peak)
    neighbours = [[] for _ in range(17)]
    for e, (parent, child) in enumerate(EDGES):
        neighbours[parent].append((child, [e, 16 + e]))
        neighbours[child].append((parent, [32 + e, 48 + e]))

    found = []
    for i in np.argsort(-score[ys, xs, ks]):
        y, x, k = int(ys[i]), int(xs[i]), int(ks[i])
        y, x = y + short[y, x, k], x + short[y, x, 17 + k]
        y, x = min(max(y, 0.0), h - 1.0), min(max(x, 0.0), w - 1.0)
        if any((p[k, 0] - y) ** 2 + (p[k, 1] - x) ** 2 <= NMS_RADIUS ** 2 for _, p in found):
            continue
        # place the keypoints from the best one outwards along the edges
        pose = np.zeros((17, 3), np.float32)
        done = [False] * 17
        queue = [(-float(_sample(score, y, x, k)), k, y, x)]
        while queue:
            s, k, y, x = heapq.heappop(queue)
            if done[k]:
                continue
            done[k] = True
            pose[k] = y, x, -s
            for target, channels in neighbours[k]:
                if not done[target]:
                    ty, tx = _step(short, mid, y, x, channels, target)
                    heapq.heappush(queue, (-float(_sample(score, ty, tx, target)), target, ty, tx))
        # a keypoint that an earlier pose holds does not count
        counted = [s for k, (y, x, s) in enumerate(pose)
                   if not any((p[k, 0] - y) ** 2 + (p[k, 1] - x) ** 2 <= NMS_RADIUS ** 2
                              for _, p in found)]
        found.append((sum(counted) / 17, pose))
        if len(found) == limit:
            break
    found = sorted((f for f in found if f[0] >= POSE_MIN), key=lambda f: -f[0])
    scale = np.array([STRIDE / ((h - 1) * STRIDE + 1), STRIDE / ((w - 1) * STRIDE + 1), 1], np.float32)
    return [(float(s), p * scale) for s, p in found]


def tag_poses(outs, threshold, limit=10):
    """Poses of HigherHRNet in the form of poses(). The network sends 30
    candidates for each keypoint as three tensors: tag, position in the heat
    map and score. Candidates with close tags are one person. A pose needs
    one keypoint with a score of threshold or more. Its score is the mean
    score of its 17 keypoints."""
    if len(outs) < 3:
        return None
    tag, pos, val = (np.asarray(o["data"], np.float64) for o in outs[:3])
    if not tag.shape == pos.shape == val.shape == (30, 17):
        return None
    rows, cols = TAG_MAP
    people = []
    for k in TAG_ORDER:
        cand, cells = [], []
        for i in np.argsort(-val[:, k], kind="stable"):
            y, x = divmod(int(round(pos[i, k])), cols)
            if val[i, k] > TAG_SCORE_MIN and all((y - cy) ** 2 + (x - cx) ** 2 > TAG_NMS ** 2
                                                 for cy, cx in cells):
                cand.append(int(i))
                cells.append((y, x))
        means = [sum(tags) / len(tags) for _, tags in people]
        pairs = sorted((round(abs(tag[i, k] - m)) * 100 - val[i, k], i, j)
                       for i in cand for j, m in enumerate(means) if abs(tag[i, k] - m) < TAG_MAX)
        match, taken = {}, set()
        for _, i, j in pairs:
            if i not in match and j not in taken:
                match[i] = j
                taken.add(j)
        for i in cand:
            if i not in match:
                people.append((np.zeros((17, 3), np.float32), []))
                match[i] = len(people) - 1
            kp, tags = people[match[i]]
            y, x = divmod(int(round(pos[i, k])), cols)
            kp[k] = (y + 0.5) / rows, (x + 0.5) / cols, val[i, k]
            tags.append(tag[i, k])
    found = [(float(kp[:, 2].mean()), kp) for kp, _ in people if kp[:, 2].max() >= threshold]
    return sorted((f for f in found if f[0] >= TAG_POSE_MIN), key=lambda f: -f[0])[:limit]
