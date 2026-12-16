#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <memory>
#include <thread>

#include "../src/node_config.h"
#include "../src/orchestrator_service.h"
#include "../src/recovery_service.h"
#include "../src/schedinfo_service.h"

std::unique_ptr<timpani::orchestrator::OrchestratorServiceImpl>
    g_orchestrator_service;

class RecoveryServiceTest : public ::testing::Test
{
  protected:
    void SetUp() override
    {
        g_orchestrator_service.reset();
    }
};

TEST_F(RecoveryServiceTest, UnknownPolicyReturnsSuccess)
{
    RecoveryServiceImpl service(nullptr);
    RecoveryCommand request;
    request.set_workload_id("workload-1");
    request.set_recovery_policy(schedinfo::v1::RECOVERY_UNKNOWN);
    Response response;
    grpc::ServerContext context;

    const grpc::Status status =
        service.EnforceRecoveryPolicy(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.status(), 0);
}

TEST_F(RecoveryServiceTest, RestartPolicyReturnsSuccess)
{
    RecoveryServiceImpl service(nullptr);
    RecoveryCommand request;
    request.set_workload_id("workload-1");
    request.set_recovery_policy(schedinfo::v1::RECOVERY_RESTART);
    Response response;
    grpc::ServerContext context;

    const grpc::Status status =
        service.EnforceRecoveryPolicy(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.status(), 0);
}

TEST_F(RecoveryServiceTest, TerminatePolicyReturnsSuccess)
{
    RecoveryServiceImpl service(nullptr);
    RecoveryCommand request;
    request.set_workload_id("workload-1");
    request.set_recovery_policy(schedinfo::v1::RECOVERY_TERMINATE);
    Response response;
    grpc::ServerContext context;

    const grpc::Status status =
        service.EnforceRecoveryPolicy(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.status(), 0);
}

TEST_F(RecoveryServiceTest, StopPolicyReportsFailureWithoutOrchestrator)
{
    RecoveryServiceImpl service(nullptr);
    RecoveryCommand request;
    request.set_workload_id("workload-1");
    request.set_recovery_policy(schedinfo::v1::RECOVERY_STOP);
    Response response;
    grpc::ServerContext context;

    const grpc::Status status =
        service.EnforceRecoveryPolicy(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.status(), -1);
}

TEST_F(RecoveryServiceTest, StopPolicySucceedsWithOrchestrator)
{
    g_orchestrator_service =
        std::make_unique<timpani::orchestrator::OrchestratorServiceImpl>();
    RecoveryServiceImpl service(nullptr);
    RecoveryCommand request;
    request.set_workload_id("workload-1");
    request.set_recovery_policy(schedinfo::v1::RECOVERY_STOP);
    Response response;
    grpc::ServerContext context;

    const grpc::Status status =
        service.EnforceRecoveryPolicy(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.status(), 0);
}

// DT-02-R4/R5: Phase 0 RECOVERY_STOP settles only after correlated TableApplied
TEST_F(RecoveryServiceTest, Phase0StopPolicyFailsForUnknownWorkloadWithoutSend)
{
    auto config = std::make_shared<NodeConfigManager>();
    NodeConfig node;
    node.name = "node1";
    node.available_cpus = {2};
    config->AddNodeConfig(node);

    timpani::orchestrator::OrchestratorServiceImpl orchestrator;
    SchedInfoServer sched_server(config);
    ASSERT_TRUE(sched_server.EnablePhase0(orchestrator));

    RecoveryServiceImpl service(&sched_server);
    RecoveryCommand request;
    request.set_workload_id("missing_wl");
    request.set_recovery_policy(schedinfo::v1::RECOVERY_STOP);
    Response response;
    grpc::ServerContext context;

    const grpc::Status status =
        service.EnforceRecoveryPolicy(&context, &request, &response);

    EXPECT_TRUE(status.ok());
    EXPECT_EQ(response.status(), -1);
}

// TC-P0-EDGE-07 (DEF-07, #101): Unsupported recovery policies must be rejected
// in Phase 0 mode instead of silently returning status=0.
// Disabled until #101 is fixed.
TEST_F(RecoveryServiceTest,
       DISABLED_Phase0RejectsUnsupportedRestartAndTerminatePolicies)
{
    auto config = std::make_shared<NodeConfigManager>();
    NodeConfig node;
    node.name = "node1";
    node.available_cpus = {2};
    config->AddNodeConfig(node);

    timpani::orchestrator::OrchestratorServiceImpl orchestrator;
    SchedInfoServer sched_server(config);
    ASSERT_TRUE(sched_server.EnablePhase0(orchestrator));

    RecoveryServiceImpl service(&sched_server);
    for (const auto policy :
         {schedinfo::v1::RECOVERY_RESTART, schedinfo::v1::RECOVERY_TERMINATE,
          schedinfo::v1::RECOVERY_UNKNOWN}) {
        RecoveryCommand request;
        request.set_workload_id("W1");
        request.set_recovery_policy(policy);
        Response response;
        grpc::ServerContext context;
        const grpc::Status status =
            service.EnforceRecoveryPolicy(&context, &request, &response);
        EXPECT_TRUE(status.ok());
        EXPECT_EQ(response.status(), -1) << "policy=" << policy;
    }
}