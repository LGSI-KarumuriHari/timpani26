#!/bin/bash
# SPDX-FileCopyrightText: Copyright 2024 LG Electronics Inc.
# SPDX-License-Identifier: Apache-2.0

set -e

LOG_FILE="dockerbuild_results.log"

echo "Running Docker Build..." | tee -a $LOG_FILE

#git config --global --add safe.directory /__w/PICCOLO/PICCOLO
git_hash=$(git rev-parse --short "$GITHUB_SHA")
git_branch=${GITHUB_REF#refs/heads/}
# NOTE: The registry path may be invalid for your environment.
#       Set REGISTRY to match each developer's own environment.
REGISTRY="${REGISTRY:-localhost}"
docker build -t ${REGISTRY}/demo/${git_branch}/piccolo:${git_hash} -f containers/Dockerfile . | tee -a $LOG_FILE
# Is tagging required?
# docker tag ${REGISTRY}/demo/${git_branch}/piccolo:${git_hash} ${REGISTRY}/demo/${git_branch}/piccolo:latest | tee -a $LOG_FILE
docker push ${REGISTRY}/demo/${git_branch}/piccolo:${git_hash} | tee -a $LOG_FILE

if [[ "$FAILED" -gt 0 ]]; then
    echo "::error ::Docker build and push failed! Check logs." | tee -a $LOG_FILE
    exit 1
fi

echo "Docker pushed successfully!" | tee -a $LOG_FILE
