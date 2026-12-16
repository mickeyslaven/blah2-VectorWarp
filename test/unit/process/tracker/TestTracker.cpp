/// @file TestTracker.cpp
/// @brief Unit test for Tracker.cpp
/// @author 30hours

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_message.hpp>
#include <catch2/matchers/catch_matchers_floating_point.hpp>

#include "data/Detection.h"
#include "data/Track.h"
#include "process/tracker/Tracker.h"
#include "process/tracker/TrackerDiagnosticsJson.h"
#include "process/ambiguity/GpuResidentQualification.h"
#include "data/meta/Constants.h"
#include "rapidjson/document.h"
#include "rapidjson/writer.h"
#include "rapidjson/stringbuffer.h"

#include <string>
#include <vector>
#include <random>
#include <iostream>
#include <set>
#include <cmath>
#include <limits>
#include <chrono>

TEST_CASE("CPU tracker diagnostics JSON reports exclusive radar-only frame counters", "[tracker][json]")
{
  Tracker tracker(2, 3, 3, .5, 10, 50, .6, 7, true);
  Detection first(100, 100, 10);
  tracker.process(&first, 1000);
  Detection next({99.4, 130, 99.4, 99.4}, {100, 100, 120, 100}, {10, 5, 5, 5});
  tracker.process(&next, 1500);
  const auto& counters = tracker.frame_diagnostics();
  rapidjson::StringBuffer buffer;
  rapidjson::Writer<rapidjson::StringBuffer> writer(buffer);
  writeTrackerFrameDiagnostics(writer, counters);
  rapidjson::Document json;
  json.Parse(buffer.GetString());
  REQUIRE_FALSE(json.HasParseError());
  CHECK(std::string(json["schema"].GetString()) == "vectorwarp-tracker-frame-diagnostics-v2");
  CHECK(json["truth_blind"].GetBool());
  CHECK(json["detections"].GetUint64() == 4);
  CHECK(json["pair_innovation_rejected"].GetUint64() == 0);
  CHECK(json["pair_delay_rejected"].GetUint64() == 1);
  CHECK(json["pair_doppler_rejected"].GetUint64() == 1);
  CHECK(json["pair_in_gate"].GetUint64() == 2);
  CHECK(json["associations"].GetUint64() == 1);
  CHECK(json["birth_snr_rejected"].GetUint64() == 3);
  CHECK(json["birth_minimum_snr_rejected"].GetUint64() == 3);
  CHECK(json["birth_shallow_support_rejected"].GetUint64() == 0);
  CHECK(json["birth_exclusive_rejected"].GetUint64()==0);
  CHECK(json["promotions"].GetUint64() == 0); // unresolved same-delay Doppler pair
  CHECK(json["candidate_track_pairs"].GetUint64() ==
    json["pair_already_claimed"].GetUint64() + json["pair_delay_rejected"].GetUint64() +
    json["pair_doppler_rejected"].GetUint64() + json["pair_innovation_rejected"].GetUint64() +
    json["pair_in_gate"].GetUint64());
  tracker.process(&next, 1500);
  CHECK(tracker.frame_diagnostics().noOp);
  CHECK(tracker.frame_diagnostics().associations == 0);
  CHECK(tracker.frame_diagnostics().promotions == 0);
}

TEST_CASE("Canonical tracker publication preserves every counter and scientific bytes", "[tracker][json]")
{
  TrackerFrameDiagnostics counters;counters.noOp=true;
  uint64_t value=UINT64_C(0x100000000);
  for(const auto& field:trackerDiagnosticFields)counters.*field.member=++value;
  const std::string product="{\"timestamp\":123,\"n\":0,\"data\":[],\"exact\":0.12345678901234567}";
  const auto publication=annotateTrackerFrameDiagnostics(product,counters);
  CHECK(publication.compare(0,product.size()-1,product,0,product.size()-1)==0);
  rapidjson::Document json;json.Parse(publication.c_str());
  REQUIRE_FALSE(json.HasParseError());
  const auto& diagnostics=json["trackerDiagnostics"];
  CHECK(diagnostics["no_op"].GetBool());
  for(const auto& field:trackerDiagnosticFields)
    CHECK(diagnostics[field.name].GetUint64()==counters.*field.member);
  CHECK(diagnostics.MemberCount()==trackerDiagnosticCount+5);
}

TEST_CASE("T01 canonical comb births retain strength and ordered ties", "[tracker][admission]")
{
  for(bool adaptive:{false,true})for(bool range:{false,true})for(bool ties:{false,true}) {
    std::vector<unsigned> order{0,1,2};
    do {
      std::vector<double> delay,doppler,snr;
      for(auto i:order){delay.push_back(range?20:8+12*i);doppler.push_back(range?-16+16*int(i):2*int(i));snr.push_back(ties?10:8+2*i);}
      Tracker tracker(1,4,4,.5,0,100000,1,5,adaptive);
      Detection input(delay,doppler,snr);const auto tracks=tracker.process(&input,1000);
      REQUIRE(tracks->get_n()==1);
      const auto winner=ties?0:std::find(order.begin(),order.end(),2)-order.begin();
      CHECK(tracks->get_current(0).get_delay().front()==delay[winner]);
      CHECK(tracks->get_current(0).get_doppler().front()==doppler[winner]);
      CHECK(tracks->get_state(0)==(range?"TENTATIVE":"ACTIVE"));
      CHECK(tracker.frame_diagnostics().birthDopplerCombRejected==uint64_t(range?0:2));
      CHECK(tracker.frame_diagnostics().birthRangeCombRejected==uint64_t(range?2:0));
    }while(std::next_permutation(order.begin(),order.end()));
  }
  Tracker control(1,4,4,.5,0,100000,1,5,true);
  Detection independent({8,20,34},{-20,0,20},{10,10,10});
  CHECK(control.process(&independent,1000)->get_nState("ACTIVE")==3);
}

TEST_CASE("T02 range ambiguity retains measured votes without premature promotion", "[tracker][admission]")
{
  for(uint32_t minimum:{1u,2u}) {
    Tracker tracker(minimum,3,3,.5,0,100000,1,5,true);
    Detection ambiguous({20,20},{-8,8},{10,10});
    for(uint64_t frame=1;frame<=2;++frame) {
      auto tracks=tracker.process(&ambiguous,500*frame);
      REQUIRE(tracks->get_n()==2);CHECK(tracks->get_nState("ACTIVE")==0);
    }
    Detection resolved(20,-8,10);
    auto tracks=tracker.process(&resolved,1500);
    REQUIRE(tracks->get_n()==1);CHECK(tracks->get_state(0)=="ACTIVE");
    Detection none(std::vector<double>{},std::vector<double>{},std::vector<double>{});
    CHECK(tracker.process(&none,2000)->get_state(0)=="COASTING");
    for(uint64_t frame=5;frame<=7;++frame)tracks=tracker.process(&none,500*frame);
    CHECK(tracks->get_n()==0);
  }
}

TEST_CASE("T02b range-comb birth capacity caps persistent same-delay candidates without dropping pairs", "[tracker][admission]")
{
  Tracker tracker(4, 25, 10, .5, 0, 100000, 1, 5, true);
  // Frame 1: a 2-peak range pair still seeds both tracks (preserves T02).
  Detection pair({20.0, 20.1}, {-40.0, 40.0}, {10.0, 10.0});
  REQUIRE(tracker.process(&pair, 1000)->get_n() == 2);
  // Frame 2: with 2 live siblings in (1.0, 1.5] bins, ambiguous comb peaks (dd=1.35 and dd=0.7) are rejected.
  Detection comb({20.0, 20.1, 21.35, 20.7}, {-40.0, 40.0, 120.0, -80.0}, {10.0, 10.0, 10.0, 10.0});
  auto afterComb = tracker.process(&comb, 1500);
  CHECK(afterComb->get_n() == 2);
  CHECK(tracker.frame_diagnostics().birthRangeCombRejected == 2);
  CHECK(tracker.frame_diagnostics().birthDopplerCombRejected == 0);
  // Frame 3: an isolated non-comb detection within +-1.0 bin is allowed as a 3rd sibling.
  Detection isolatedOnly({20.5}, {-80.0}, {10.0});
  CHECK(tracker.process(&isolatedOnly, 2000)->get_n() == 3);
  CHECK(tracker.frame_diagnostics().birthRangeCombRejected == 0);
  CHECK(tracker.frame_diagnostics().birthDopplerCombRejected == 0);
  // Frame 4: a 4th isolated detection within +-1.0 bin is capped.
  Detection isolatedFourth({20.4}, {100.0}, {10.0});
  CHECK(tracker.process(&isolatedFourth, 2500)->get_n() == 3);
  CHECK(tracker.frame_diagnostics().birthRangeCombRejected == 1);
  CHECK(tracker.frame_diagnostics().birthDopplerCombRejected == 0);
  // Frame 5: an isolated detection strictly in (1.0, 1.5] from the column is not blocked by the 1.0-bin isolated radius.
  Detection isolatedOuter({21.4}, {120.0}, {10.0});
  CHECK(tracker.process(&isolatedOuter, 3000)->get_n() == 4);
  CHECK(tracker.frame_diagnostics().birthRangeCombRejected == 0);
  CHECK(tracker.frame_diagnostics().birthDopplerCombRejected == 0);
}

TEST_CASE("T03 canonical tracker accepts first interior and final signed-grid columns", "[tracker][admission]")
{
  for(double delay:{-4.,0.,4.})for(double doppler:{-2.,0.,2.}) {
    Tracker tracker(1,3,3,.5,0,100000,1,5,true);
    tracker.configureGrid({-4,-3,-2,-1,0,1,2,3,4},{-2,0,2});
    Detection input(delay,doppler,10);
    CHECK(tracker.process(&input,1000)->get_nState("ACTIVE")==1);
    CHECK(tracker.process(&input,1500)->get_n()==1);
    CHECK(tracker.frame_diagnostics().associations==1);
  }
}

TEST_CASE("T05 finite stationary cutoff is inclusive and permits measured recovery", "[tracker][stationary]")
{
  for(double sign:{-1.,1.})for(double outside:{std::nextafter(2.,3.),2.01})for(double maximum:{0.,2.}) {
    TrackerRecoveryConfig recovery{true,3,maximum,65536};
    Tracker tracker(2,6,4,.5,0,100000,1,5,true,{},true,9.210340371976184,{},recovery);
    Detection boundary(20,sign*2,10);
    for(uint64_t frame=1;frame<=4;++frame)tracker.process(&boundary,500*frame);
    CHECK(tracker.frame_diagnostics().stationaryQuarantined==1);
    Detection next(20,sign*outside,10);const auto tracks=tracker.process(&next,2500);
    REQUIRE(tracks->get_n()==1);
    CHECK(tracker.frame_diagnostics().stationaryQuarantined==uint64_t(maximum==0));
    CHECK(tracks->get_state(0)==(maximum==0?"TENTATIVE":"ACTIVE"));
  }
}

TEST_CASE("Measured seed counts toward early M-of-N confirmation", "[tracker][confirmation]")
{
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 509000000.0;
  for (unsigned mask = 1; mask < 64; mask += 2) {
    Tracker tracker(4, 6, 3, .5, 10, rangeRes, lambda, 7, true);
    unsigned hits = 0;
    bool confirmed = false;
    for (unsigned frame = 0; frame < 6; ++frame) {
      const bool hit = (mask & (1u << frame)) != 0;
      hits += hit;
      Detection detection = hit ? Detection(100-lambda*100*.5*frame/rangeRes, 100, 10) :
        Detection(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
      auto tracks = tracker.process(&detection, 1000 + 500*frame);
      for (unsigned index = 0; index < tracks->get_n(); ++index) {
        const auto state = tracks->get_state(index);
        if (state == "ACTIVE" || state == "COASTING") {
          CHECK(hits >= 4);
          confirmed = true;
        } else CHECK(tracks->get_nAssociated(index) < 6);
      }
      if (mask == 63 && frame == 3) {
        REQUIRE(tracks->get_n() == 1);
        CHECK(tracks->get_state(0) == "ACTIVE");
      }
      const auto& d = tracker.frame_diagnostics();
      CHECK(d.pairs == d.pairClaimed + d.pairDelayRejected + d.pairDopplerRejected +
        d.pairInnovationRejected + d.pairInGate);
      CHECK(d.tracksAfter == d.tracksBefore - d.tentativeExpired - d.inactivityDeleted + d.initiated);
    }
    CHECK(confirmed == (hits >= 4));
  }
}

TEST_CASE("Tentative lifetime is bounded despite recurring sparse detections", "[tracker][confirmation]")
{
  Tracker tracker(4, 6, 3, .5, 10, 50, .6, 7, true);
  unsigned expiries = 0;
  for (unsigned frame = 0; frame < 60; ++frame) {
    Detection detection = frame % 3 == 0 ? Detection(100-.6*100*.5*frame/50, 100, 10) :
      Detection(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    auto tracks = tracker.process(&detection, 1000 + 500*frame);
    expiries += tracker.frame_diagnostics().tentativeExpired;
    for (unsigned index = 0; index < tracks->get_n(); ++index) {
      CHECK(tracks->get_state(index) != "ACTIVE");
      CHECK(tracks->get_nAssociated(index) < 6);
    }
  }
  CHECK(expiries == 10);
}

TEST_CASE("First adaptive reassociation uses actual elapsed missed time", "[tracker][adaptive]")
{
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 509000000.0;
  for (bool uneven : {false, true}) {
    Tracker tracker(4, 6, 3, .5, 10, rangeRes, lambda, 7, true);
    Detection first(100, 100, 10);
    tracker.process(&first, 1000);
    Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
    tracker.process(&empty, uneven ? 1300 : 1500);
    const double elapsed = uneven ? 1.1 : 1.;
    // maxAcc=10 at CPI=.5 has the canonical quantized span 8 Hz/s.
    Detection next(100-lambda*(100*elapsed+4*elapsed*elapsed)/rangeRes, 100+8*elapsed, 10);
    auto tracks = tracker.process(&next, uneven ? 2100 : 2000);
    REQUIRE(tracks->get_n() == 1);
    CHECK(tracks->get_nInactive(0) == 0);
    CHECK_THAT(tracks->get_acceleration(0), Catch::Matchers::WithinAbs(8, 1e-9));
  }
  Tracker rejected(4, 6, 3, .5, 10, rangeRes, lambda, 7, true);
  Detection first(100, 100, 10);
  rejected.process(&first, 1000);
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  rejected.process(&empty, 1500);
  Detection outside(100-lambda*107.5/rangeRes, 115, 10);
  auto tracks = rejected.process(&outside, 2000);
  REQUIRE(tracks->get_n() == 2);
  CHECK(tracks->get_nInactive(0) == 2);
  CHECK(rejected.frame_diagnostics().pairDopplerRejected == 1);
}

/// @brief Test constructor.
/// @details Check constructor parameters created correctly.
TEST_CASE("Constructor", "[constructor]")
{
  uint32_t m = 3;
  uint32_t n = 5;
  uint32_t nDelete = 5;
  double cpi = 1;
  double maxAccInit = 10;
  double fs = 2000000;
  double rangeRes = (double)Constants::c/fs;
  double fc = 204640000;
  double lambda = (double)Constants::c/fc;
  Tracker tracker = Tracker(m, n, nDelete, 
    cpi, maxAccInit, rangeRes, lambda);
}

TEST_CASE("Adaptive initiation creates one candidate per detection", "[tracker][adaptive]")
{
  constexpr double cpi = .5;
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 527000000.0;
  Detection detection(10, 100, 8);
  Tracker hypotheses(4, 6, 3, cpi, 10, rangeRes, lambda, 5, false);
  Tracker adaptive(4, 6, 3, cpi, 10, rangeRes, lambda, 5, true);
  CHECK(hypotheses.process(&detection, 1000)->get_n() == 5);
  CHECK(adaptive.process(&detection, 1000)->get_n() == 1);
}

TEST_CASE("Adaptive gate retains a target through its first acceleration update",
  "[tracker][adaptive]")
{
  constexpr double cpi = .5;
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 527000000.0;
  Tracker adaptive(4, 6, 3, cpi, 10, rangeRes, lambda, 5, true);
  Detection first(10, 100, 8);
  auto initial = adaptive.process(&first, 1000);
  REQUIRE(initial->get_n() == 1);
  Detection accelerated(10 - lambda * 102.5 * cpi / rangeRes, 105, 8);
  auto associated = adaptive.process(&accelerated, 1500);
  REQUIRE(associated->get_n() == 1);
  CHECK(associated->get_state(0) == "ASSOCIATED");
}

TEST_CASE("Adaptive association retains normalized centroid uncertainty",
  "[tracker][adaptive][association][continuity]")
{
  constexpr double cpi = .5;
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 551000000.0;
  Tracker tracker(2, 4, 3, cpi, 10, rangeRes, lambda, 5, true,
    {}, true);
  Detection first(20, 0, 8);
  REQUIRE(tracker.process(&first, 1000)->get_n() == 1);

  // Centroid noise is inside the configured normalized innovation ellipse,
  // even while the first acceleration estimate is being fitted.
  Detection jittered(22, 0, 8);
  const auto tracks = tracker.process(&jittered, 1500);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nAssociated(0) == 2);
  CHECK(tracker.frame_diagnostics().associations == 1);
  CHECK(tracker.frame_diagnostics().initiated == 0);
}

TEST_CASE("Adaptive gate reacquires a confirmed maneuvering track after one miss",
  "[tracker][adaptive][continuity]")
{
  constexpr double cpi = .5;
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 527000000.0;
  Tracker adaptive(2, 4, 3, cpi, 10, rangeRes, lambda, 5, true);
  Detection first(10, 100, 8);
  REQUIRE(adaptive.process(&first, 1000)->get_n() == 1);
  Detection second(10 - lambda * 100 * cpi / rangeRes, 100, 8);
  auto confirmed = adaptive.process(&second, 1500);
  REQUIRE(confirmed->get_n() == 1);
  REQUIRE(confirmed->get_state(0) == "ACTIVE");

  Detection absent({}, {}, {});
  auto coast = adaptive.process(&absent, 2000);
  REQUIRE(coast->get_n() == 1);
  REQUIRE(coast->get_state(0) == "COASTING");

  // Eight hertz is outside the ordinary normalized half-second Doppler gate,
  // but inside the configured +/-10 Hz/s acceleration envelope over the full
  // second since the last measurement.
  Detection maneuvering(10 - lambda * (100 + .5 * 8) / rangeRes, 108, 8);
  auto reacquired = adaptive.process(&maneuvering, 2500);
  REQUIRE(reacquired->get_n() == 1);
  CHECK(reacquired->get_state(0) == "ACTIVE");
  CHECK(reacquired->get_nInactive(0) == 0);
  CHECK(adaptive.frame_diagnostics().associations == 1);
}

/// @brief Test process for an ACTIVE track.
TEST_CASE("Process ACTIVE track constant acc", "[process]")
{
  uint32_t m = 3;
  uint32_t n = 5;
  uint32_t nDelete = 5;
  double cpi = 1;
  double maxAccInit = 10;
  double fs = 2000000;
  double rangeRes = (double)Constants::c/fs;
  double fc = 204640000;
  double lambda = (double)Constants::c/fc;
  Tracker tracker = Tracker(m, n, nDelete, 
    cpi, maxAccInit, rangeRes, lambda);
  
  
  // create detections with constant acc 5 Hz/s
  std::vector<uint64_t> timestamp = {0,1,2,3,4,5,6,7,8,9,10};
  std::vector<double> delay = {10};
  std::vector<double> doppler = {-20,-15,-10,-5,0,5,10,15,20,25};

  std::string state = "ACTIVE";
}

/// @brief Test predict for kinematics equations.
TEST_CASE("Test predict", "[predict]")
{
  uint32_t m = 3;
  uint32_t n = 5;
  uint32_t nDelete = 5;
  double cpi = 1;
  double maxAccInit = 10;
  double fs = 2000000;
  double rangeRes = (double)Constants::c/fs;
  double fc = 204640000;
  double lambda = (double)Constants::c/fc;
  Tracker tracker = Tracker(m, n, nDelete, 
    cpi, maxAccInit, rangeRes, lambda);

  Detection input = Detection(10, -20, 0);
  double acc = 5;
  double T = 1;
  Detection prediction = tracker.predict(input, acc, T);
  Detection prediction_truth = Detection(10 + 17.5 * lambda / rangeRes, -15, 0);

  CHECK_THAT(prediction.get_delay().front(), 
    Catch::Matchers::WithinAbs(prediction_truth.get_delay().front(), 0.01));
  CHECK_THAT(prediction.get_doppler().front(), 
    Catch::Matchers::WithinAbs(prediction_truth.get_doppler().front(), 0.01));
}

TEST_CASE("Persistent broad Doppler ridges block only new track births",
  "[tracker][doppler-ridge]")
{
  DopplerRidgeConfig ridge{true, 3, 2.0, .25};
  Tracker tracker(2, 2, 1, .5, 0, 50, 1, -100, true, ridge);
  for (uint64_t frame = 0; frame < 3; ++frame)
  {
    const double offset = double(frame) * 20;
    Detection detections({offset, offset + 10}, {120, 121}, {12, 12});
    const auto tracks = tracker.process(&detections, 1000 + frame * 500);
    CHECK(tracks->get_n() == (frame < 2 ? 2 : 0));
  }
}

TEST_CASE("An isolated moving return cannot teach a Doppler ridge",
  "[tracker][doppler-ridge]")
{
  DopplerRidgeConfig ridge{true, 2, 2.0, .25};
  Tracker tracker(2, 2, 1, .5, 0, 50, 1, -100, true, ridge);
  for (uint64_t frame = 0; frame < 4; ++frame)
  {
    Detection detection(20 + frame * 20, 120, 12);
    const auto tracks = tracker.process(&detection, 1000 + frame * 500);
    CHECK(tracks->get_n() == 1);
  }
}

TEST_CASE("Track histories are bounded without limiting M-of-N promotion", "[track]")
{
  Track track;
  const auto index = track.add(Detection(0, 0, 1));
  for (int i = 1; i <= 500; ++i) {
    track.set_state(index, "ASSOCIATED");
    track.set_current(index, Detection(i, -i, 1));
  }
  track.promote(index, 250, 255);
  CHECK(track.get_state(index) == "ACTIVE");
  CHECK(track.get_nAssociated(index) == 501);
  rapidjson::Document doc;
  doc.Parse(track.to_json(0).c_str());
  REQUIRE_FALSE(doc.HasParseError());
  const auto& data = doc["data"][0];
  CHECK(data["n"].GetUint64() == 501);
  CHECK(data["associated_delay"].Size() == 100);
  CHECK(data["associated_doppler"].Size() == 100);
  CHECK(data["associated_state"].Size() == 100);
  CHECK(data["associated_delay"][0].GetDouble() == 401);
  CHECK(data["associated_delay"][99].GetDouble() == 500);
  CHECK(std::string(data["associated_state"][99].GetString()) == "ACTIVE");
}

TEST_CASE("Removing a track keeps per-track counters aligned", "[track]")
{
  Track track;
  track.add(Detection(1, 1, 1));
  track.add(Detection(2, 2, 2));
  track.set_nInactive(0, 5);
  track.set_nInactive(1, 1);
  track.set_state(1, "ASSOCIATED");
  track.set_current(1, Detection(3, 3, 3));
  track.remove(0);
  CHECK(track.get_n() == 1);
  CHECK(track.get_nInactive(0) == 1);
  CHECK(track.get_nAssociated(0) == 2);
  CHECK(track.get_current(0).get_delay().front() == 3);
}

TEST_CASE("Association follows predicted position and preserves the measurement", "[tracker]")
{
  Tracker tracker(2, 3, 1, 1, 0, 100, 2);
  Detection first(20, -10, 5);
  tracker.process(&first, 1000);
  Detection second(20.25, -10.2, 8);
  auto tracks = tracker.process(&second, 2000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nInactive(0) == 0);
  CHECK(tracks->get_current(0).get_delay().front() == 20.25);
  CHECK(tracks->get_nAssociated(0) == 2);
  Detection third(20.5, -10.4, 8);
  tracks = tracker.process(&third, 3000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_state(0) == "ACTIVE");
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  tracks = tracker.process(&empty, 4000);
  CHECK(tracks->get_state(0) == "COASTING");
  CHECK(tracks->get_nInactive(0) == 1);
  Detection reacquired(20.95, -10.8, 8);
  tracks = tracker.process(&reacquired, 5000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_state(0) == "ACTIVE");
  CHECK(tracks->get_nInactive(0) == 0);
  tracks = tracker.process(&reacquired, 5000);
  CHECK(tracks->get_nAssociated(0) == 4);
  tracks = tracker.process(&reacquired, 4999);
  CHECK(tracks->get_nAssociated(0) == 4);
  tracker.process(&empty, 6000);
  tracks = tracker.process(&empty, 7000);
  CHECK(tracks->get_n() == 0);
}

TEST_CASE("Multiple stale tracks are removed without skipping or corrupting indices", "[tracker]")
{
  Tracker tracker(1, 2, 0, 1, 0, 100, 2);
  Detection first({10, 50, 90}, {-10, 10, 30}, {1, 1, 1});
  REQUIRE(tracker.process(&first, 1000)->get_n() == 3);
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  CHECK(tracker.process(&empty, 2000)->get_n() == 0);
  CHECK(tracker.process(&first, 3000)->get_n() == 3);
}

TEST_CASE("Weak detections cannot initiate conservative tracks", "[tracker]")
{
  Tracker tracker(1, 1, 3, 1, 0, 100, 2, 7);
  Detection weak(10, 20, 6.99);
  auto tracks = tracker.process(&weak, 1000);
  CHECK(tracks->get_n() == 0);
  Detection strong(10, 20, 7.0);
  tracks = tracker.process(&strong, 2000);
  CHECK(tracks->get_n() == 1);
  CHECK(tracks->get_state(0) == "ACTIVE");
}

namespace {
Detection::Evidence sourceEvidence(uint64_t epoch, uint64_t newest, uint8_t depth)
{
  if (depth != 1 && depth != 2 && depth != 4 && depth != 8)
    throw std::invalid_argument("Test evidence depth is not canonical");
  Detection::Evidence value;
  value.epoch = epoch;
  value.newestSequence = newest;
  value.depth = depth;
  value.bank = depth <= 2 ? 1 : depth == 4 ? 2 : 3;
  value.delayMotion = 0;
  value.dopplerMotion = 0;
  for (uint8_t i = 0; i < depth; ++i) value.sequences[i] = newest - i;
  return value;
}

Detection temporalDetection(uint64_t epoch, uint64_t newest, uint8_t depth)
{
  Detection result(10, 0, 10);
  result.set_evidence({sourceEvidence(epoch, newest, depth)});
  return result;
}
}

TEST_CASE("Four independent returns confirm across eight evidence-bearing misses",
          "[tracker][temporal][birth]")
{
  Tracker tracker(4, 25, 10, .5, 24, 50, .55, 7, true);
  tracker.configureMaximumEvidenceDepth(8);
  // Integration depth bounds shared source samples. The configured deletion
  // interval independently permits a longer gap between physical returns.
  for (uint64_t sequence = 1; sequence <= 12; ++sequence) {
    const bool hit = sequence == 1 || sequence >= 10;
    Detection input = hit ? Detection(100, 0, 15) : Detection(1100, -500, 0);
    input.set_evidence({sourceEvidence(1, sequence, 1)});
    const auto tracks = tracker.process(&input, sequence * 500);
    REQUIRE(tracks->get_n() == 1);
    CHECK(tracks->get_nState("ACTIVE") == (sequence == 12 ? 1 : 0));
    if (sequence == 12) CHECK(tracks->get_nAssociated(0) == 4);
  }
}

TEST_CASE("Deep temporal products require accumulated support for weak births", "[tracker][temporal][birth]")
{
  CHECK_FALSE(tracker_weak_birth::weakBirthSupportEligible(6.99, 8, 2));
  CHECK(tracker_weak_birth::weakBirthSupportEligible(6.99, 8, 4));
  CHECK(tracker_weak_birth::weakBirthSupportEligible(7.0, 8, 1));
  CHECK(tracker_weak_birth::weakBirthSupportEligible(5.0, 2, 1));

  const auto detected=[](double snr,uint8_t depth,uint64_t sequence) {
    Detection result(10,0,snr);
    result.set_evidence({sourceEvidence(1,sequence,depth)});
    return result;
  };
  Tracker tracker(1,9,8,1,0,100,2,5);
  tracker.configureMaximumEvidenceDepth(8);

  auto shallow=detected(6,2,2);
  auto tracks=tracker.process(&shallow,1000);
  CHECK(tracks->get_n()==0);
  CHECK(tracker.frame_diagnostics().birthSnrRejected==1);

  CHECK(tracker.frame_diagnostics().birthMinimumSnrRejected==0);
  CHECK(tracker.frame_diagnostics().birthShallowSupportRejected==1);
  tracker.reset();
  auto belowMinimum=detected(4,4,4);
  CHECK(tracker.process(&belowMinimum,1500)->get_n()==0);
  CHECK(tracker.frame_diagnostics().birthSnrRejected==1);
  CHECK(tracker.frame_diagnostics().birthMinimumSnrRejected==1);
  CHECK(tracker.frame_diagnostics().birthShallowSupportRejected==0);

  tracker.reset();
  auto accumulated=detected(6,4,4);
  tracks=tracker.process(&accumulated,2000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracks->get_nAssociated(0)==1);

  tracker.reset();
  auto shallowAfterReset=detected(6,2,2);
  tracks=tracker.process(&shallowAfterReset,2500);
  CHECK(tracks->get_n()==0);
  CHECK(tracker.frame_diagnostics().birthSnrRejected==1);

  tracker.reset();
  auto strong=detected(7,1,1);
  tracks=tracker.process(&strong,3000);
  REQUIRE(tracks->get_n()==1);

  // Weak single-CPI measurements remain useful after a track has a valid
  // accumulated-evidence birth; the gate applies only to initiation.
  auto update=detected(6,1,2);
  tracks=tracker.process(&update,4000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracks->get_nAssociated(0)==2);
}

TEST_CASE("Continuation seeds require credited ordinary priors and diagnostics stay bounded", "[tracker][lineage][seed-funnel]")
{
  Tracker tracker(4,25,7,1,0,100,2,5);
  Tracker::ContinuationSeedDiagnostics audit;
  for(uint64_t sequence=1;sequence<=4;++sequence) {
    auto measured=temporalDetection(1,sequence,1);
    tracker.process(&measured,sequence*1000);
    const auto seeds=tracker.continuationSeeds(&audit);
    REQUIRE(audit.available); REQUIRE(audit.tracks==1); REQUIRE(audit.samples.size()==1);
    CHECK(seeds.size()==tracker.continuationSeeds().size());
    CHECK(audit.eligible==1);
    CHECK(audit.stateRejected==0);
    CHECK(audit.samples[0].everConfirmed==(sequence==4));
    CHECK(audit.samples[0].credits==sequence);
    CHECK(audit.samples[0].highWaterSequence==sequence);
    CHECK(audit.samples[0].creditAgeCpis==0);
    CHECK(audit.samples[0].updates==sequence);
    CHECK(audit.samples[0].remainingUpdates==25-sequence);
  }
  auto overlap=temporalDetection(1,5,2);tracker.process(&overlap,5000);
  REQUIRE(tracker.continuationSeeds(&audit).size()==1);
  CHECK(audit.samples[0].credits==4); CHECK(audit.samples[0].highWaterSequence==4);
  CHECK(audit.samples[0].creditAgeCpis==1);
  CHECK(tracker.frame_diagnostics().confirmationOverlapRejected==1);
  tracker.reset();tracker.continuationSeeds(&audit);
  CHECK(audit.tracks==0);CHECK(audit.samples.empty());CHECK(audit.tentativeExpired==0);

  Tracker crowded(1,1,1,1,0,100,2,5,true);
  std::vector<double> delay,doppler,snr;
  for(unsigned i=0;i<40;++i){delay.push_back(10+20*i);doppler.push_back(10+20*i);snr.push_back(10);}
  Detection many(delay,doppler,snr);
  many.set_evidence(std::vector<Detection::Evidence>(40,sourceEvidence(1,1,1)));
  REQUIRE(crowded.process(&many,1000)->get_nState("ACTIVE")==40);
  const auto seeds=crowded.continuationSeeds(&audit), plain=crowded.continuationSeeds();
  REQUIRE(seeds.size()==32); REQUIRE(plain.size()==32); REQUIRE(audit.samples.size()==32);
  CHECK(audit.tracks==40);CHECK(audit.eligible==32);CHECK(audit.capacityRejected==8);
  for(size_t i=0;i<32;++i)CHECK(seeds[i].id==plain[i].id);
  const auto started=std::chrono::steady_clock::now();
  for(unsigned repeat=0;repeat<1000;++repeat)crowded.continuationSeeds(&audit);
  const auto elapsed=std::chrono::duration<double,std::milli>(std::chrono::steady_clock::now()-started).count();
  std::cout<<"seed_funnel_audit tracks=40 samples=32 repeats=1000 milliseconds="<<elapsed<<'\n';
  CHECK(elapsed<2000); // Bounded regression guard, not a CPI deadline qualification.
}

TEST_CASE("Current measurement publishes exact deduplicable CPI support", "[tracker][lineage][json]")
{
  constexpr uint64_t epoch=UINT64_C(9007199254740993), first=UINT64_C(9007199254741001);
  for(const uint8_t depth:{uint8_t(1),uint8_t(2),uint8_t(4),uint8_t(8)}) {
    Tracker tracker(1,depth+1,depth,1,0,100,2);
    std::set<std::string> support;
    std::unique_ptr<Track> tracks;
    for(uint64_t frame=0;frame<3;++frame) {
      Detection measured({10,100},{0,0},{10,10});
      measured.set_evidence(std::vector<Detection::Evidence>(2,sourceEvidence(epoch,first+frame,depth)));
      tracks=tracker.process(&measured,1000*(frame+1));
      rapidjson::Document product;product.Parse(tracks->to_json(1000*(frame+1)).c_str());
      REQUIRE(product["data"].Size()==2);
      for(const auto& track:product["data"].GetArray()) {
        REQUIRE(track["measured"].GetBool());
        const auto& evidence=track["measurement_evidence"];
        REQUIRE(evidence.IsObject());
        CHECK(std::string(evidence["epoch_exact"].GetString())==std::to_string(epoch));
        CHECK(std::string(evidence["newest_sequence_exact"].GetString())==std::to_string(first+frame));
        CHECK(evidence["cpis"].GetUint()==depth);
        REQUIRE(evidence["support_sequences_exact"].Size()==depth);
        for(uint8_t age=0;age<depth;++age) {
          const auto sequence=std::string(evidence["support_sequences_exact"][age].GetString());
          CHECK(sequence==std::to_string(first+frame-age));
          support.insert(std::to_string(epoch)+":"+sequence);
        }
      }
      const auto before=tracks->to_json(1000*(frame+1));
      tracks=tracker.process(&measured,1000*(frame+1));
      CHECK(tracker.frame_diagnostics().noOp);
      CHECK(tracks->to_json(1000*(frame+1))==before);
    }
    CHECK(support.size()==depth+2u); // Two tracks and overlapping windows earn each CPI once.
    Detection empty(std::vector<double>{},std::vector<double>{},std::vector<double>{});
    tracks=tracker.process(&empty,4000);
    rapidjson::Document coast;coast.Parse(tracks->to_json(4000).c_str());
    for(const auto& track:coast["data"].GetArray()) {
      CHECK_FALSE(track["measured"].GetBool());
      CHECK_FALSE(track.HasMember("measurement_evidence"));
    }
    tracker.reset();
    auto reset=temporalDetection(epoch+1,depth,depth);
    tracks=tracker.process(&reset,5000);
    REQUIRE(tracks->get_current(0).get_evidence().size()==1);
    CHECK(tracks->get_current(0).get_evidence()[0].epoch==epoch+1);
  }
}

TEST_CASE("Missing and malformed measurement lineage is explicitly unavailable", "[tracker][lineage][json]")
{
  Track tracks;tracks.add(Detection(10,0,10));tracks.promote(0,1,1);
  const auto published=[&]{rapidjson::Document d;d.Parse(tracks.to_json(1000).c_str());return d;};
  CHECK(published()["data"][0]["measurement_evidence"].IsNull());
  auto malformed=temporalDetection(1,8,4);auto evidence=malformed.get_evidence();
  evidence[0].depth=9;malformed.set_evidence(evidence);tracks.set_current(0,malformed);
  CHECK(published()["data"][0]["measurement_evidence"].IsNull());
  tracks.set_predicted_current(0,temporalDetection(1,8,4));
  CHECK_FALSE(published()["data"][0].HasMember("measurement_evidence"));
  CHECK(tracks.get_current(0).get_evidence().empty());
}

TEST_CASE("coherent reinforcement preserves track decisions and gives no extra confirmation", "[tracker][lineage][reinforcement]")
{
  Tracker baseline(4, 25, 20, 1, 0, 100, 2), reinforced(4, 25, 20, 1, 0, 100, 2);
  baseline.configureMaximumEvidenceDepth(8); reinforced.configureMaximumEvidenceDepth(8);
  for (uint64_t frame = 0; frame < 5; ++frame) {
    auto primary = sourceEvidence(17, 8 + frame, 1); primary.bank = 0;
    Detection ordinary(10, 0, 10), supporting(10, 0, 10);
    ordinary.set_evidence({primary});
    for (uint8_t index = 0; index < 3; ++index) {
      auto source = sourceEvidence(17, 8 + frame, 2u << index); source.bank = 5 + index;
      REQUIRE(Detection::reinforce_current(primary, source, 2 + index, 3, 10, 1, 0));
      REQUIRE_FALSE(Detection::reinforce_current(primary, source, 2 + index, 3, 10, 1, 0));
    }
    supporting.set_evidence({primary});
    auto expected = baseline.process(&ordinary, 1000 * (frame + 1));
    auto actual = reinforced.process(&supporting, 1000 * (frame + 1));
    REQUIRE(actual->get_n() == expected->get_n()); REQUIRE(actual->get_n() == 1);
    REQUIRE(actual->get_state(0) == expected->get_state(0));
    REQUIRE(actual->get_nAssociated(0) == expected->get_nAssociated(0));
    REQUIRE(actual->get_current(0).get_delay() == expected->get_current(0).get_delay());
    REQUIRE(actual->get_current(0).get_snr() == expected->get_current(0).get_snr());
    REQUIRE(reinforced.frame_diagnostics().creditedCpis == 1);
    REQUIRE(reinforced.frame_diagnostics().independentCredits == 1);
    REQUIRE(reinforced.qualificationState().front().confirmationVotes ==
      baseline.qualificationState().front().confirmationVotes);
    REQUIRE(Detection::valid_coherent_reinforcement(actual->get_current(0).get_evidence().front()));
    rapidjson::Document json; json.Parse(actual->to_json(1000 * (frame + 1)).c_str());
    if (frame) {
      const auto& support = json["data"][0]["measurement_evidence"]["coherent_reinforcement"];
      REQUIRE(support.Size() == 3);
      for (const auto& family : support.GetArray()) REQUIRE(family["independent_confirmation_credit"].GetUint() == 0);
    }
    reinforced.process(&supporting, 1000 * (frame + 1));
    REQUIRE(reinforced.frame_diagnostics().noOp);
  }
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  const auto coast = reinforced.process(&empty, 6000);
  REQUIRE(coast->get_current_source(0) == Track::Source::prediction);
  REQUIRE(coast->get_current(0).get_evidence().empty());
}

TEST_CASE("causal continuation credits disjoint measured priors without creating births", "[tracker][causal-continuation]")
{
  const auto ordinary = [](uint64_t sequence) {
    auto value = temporalDetection(9, sequence, 1);
    auto evidence = value.get_evidence(); evidence[0].bank = 0; value.set_evidence(evidence); return value;
  };
  const auto fresh = [](const std::string& id, uint64_t timestamp = 10000) {
    auto measured = temporalDetection(9, 10, 2);
    auto evidence = measured.get_evidence(); evidence[0].bank = 5; measured.set_evidence(evidence);
    auto cohort = std::make_shared<blah2::integration::CausalContinuationCohort>();
    cohort->epoch = 9; cohort->frozenSequence = 8; cohort->plannedTrackIds = {id};
    cohort->spanSamples = cohort->hopSamples = 10; cohort->familyPfa = .01 / 4.; cohort->reserve();
    return Tracker::Continuation{measured, 8, timestamp, 0, 0, 0, cohort};
  };
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  Tracker tracker(1, 17, 16, 1, 0, 100, 2);
  auto seed = ordinary(8); REQUIRE(tracker.process(&seed, 8000)->get_nState("ACTIVE") == 1);
  REQUIRE(tracker.continuationSeeds().size() == 1);
  uint32_t calls = 0;
  const auto recovered = tracker.process(&empty, 10000, [&](const std::string& id) {
    ++calls; return std::vector<Tracker::Continuation>{fresh(id)};
  });
  REQUIRE(calls == 1); REQUIRE(recovered->get_n() == 1);
  CHECK(recovered->get_state(0) == "ACTIVE");
  CHECK(recovered->get_current_source(0) == Track::Source::detector);
  CHECK(recovered->get_nAssociated(0) == 2);
  CHECK(recovered->get_current(0).get_evidence()[0].bank == 5);
  REQUIRE(tracker.consumedContinuations().size() == 1);
  CHECK(tracker.consumedContinuations()[0].id == recovered->get_id(0));
  CHECK(tracker.consumedContinuations()[0].previousState == "ACTIVE");
  CHECK(tracker.consumedContinuations()[0].timestampMs == 10000);
  CHECK(tracker.consumedContinuations()[0].frozenSequence == 8);
  CHECK(tracker.consumedContinuations()[0].state=="ACTIVE");
  CHECK(tracker.consumedContinuations()[0].independentCredit);
  CHECK(tracker.consumedContinuations()[0].retained);
  CHECK(tracker.consumedContinuations()[0].evidence.sequences == recovered->get_current(0).get_evidence()[0].sequences);
  CHECK(tracker.frame_diagnostics().associations == 1);
  CHECK(tracker.frame_diagnostics().initiated == 0);
  CHECK(tracker.frame_diagnostics().promotions == 0);
  CHECK(tracker.frame_diagnostics().independentCredits == 1);
  CHECK(tracker.frame_diagnostics().creditedCpis == 2);
  CHECK(tracker.qualificationState()[0].confirmationVotes.back());
  CHECK(tracker.continuationSeeds().empty()); // A continuation cannot seed another aperture.
  CHECK(tracker.process(&empty, 11000, [&](const std::string& id) {
    return std::vector<Tracker::Continuation>{fresh(id, 11000)};
  })->get_current_source(0) == Track::Source::prediction);
  CHECK(tracker.consumedContinuations().empty());

  SECTION("A credited ordinary tentative prior may confirm but an absent identity cannot") {
    for (bool seeded : {false, true}) {
      Tracker tentative(2, 17, 16, 1, 0, 100, 2);
      if (seeded) tentative.process(&seed, 8000);
      calls = 0;
      auto result = tentative.process(&empty, 10000, [&](const std::string& id) {
        ++calls; return std::vector<Tracker::Continuation>{fresh(id)};
      });
      CHECK(calls == uint32_t(seeded)); CHECK(result->get_n() == uint64_t(seeded));
      CHECK(result->get_nState("ACTIVE") == uint64_t(seeded));
      CHECK(tentative.frame_diagnostics().initiated == 0);
      CHECK(tentative.frame_diagnostics().promotions == uint64_t(seeded));
      CHECK(tentative.frame_diagnostics().independentCredits == uint64_t(seeded));
    }
  }
  SECTION("Ordinary association wins without consulting continuation") {
    Tracker control(1, 17, 16, 1, 0, 100, 2); control.process(&seed, 8000);
    auto power = ordinary(10); calls = 0;
    auto result = control.process(&power, 10000, [&](const std::string& id) {
      ++calls; return std::vector<Tracker::Continuation>{fresh(id)};
    });
    CHECK(calls == 0); CHECK(result->get_current(0).get_evidence()[0].bank == 0);
    CHECK(control.frame_diagnostics().independentCredits == 1);
    CHECK(control.consumedContinuations().empty());
  }
  SECTION("A disjoint future measurement fills the fourth legitimate credit") {
    Tracker hybrid(4,17,16,1,0,100,2), power(4,17,16,1,0,100,2);
    for(uint64_t sequence=6;sequence<=8;++sequence) {
      auto measured=ordinary(sequence);
      hybrid.process(&measured,sequence*1000);power.process(&measured,sequence*1000);
    }
    const auto id=hybrid.qualificationState().front().id;
    REQUIRE(hybrid.continuationSeeds().size()==1);
    hybrid.process(&empty,9000);power.process(&empty,9000);
    const auto actual=hybrid.process(&empty,10000,[&](const std::string& identity) {
      return std::vector<Tracker::Continuation>{fresh(identity)};
    });
    const auto control=power.process(&empty,10000);
    REQUIRE(actual->get_n()==1);CHECK(actual->get_id(0)==id);
    CHECK(actual->get_state(0)=="ACTIVE");CHECK(control->get_nState("ACTIVE")==0);
    CHECK(hybrid.frame_diagnostics().promotions==1);
    CHECK(hybrid.frame_diagnostics().independentCredits==1);
    CHECK(hybrid.frame_diagnostics().initiated==0);
  }
  SECTION("An overlapping measurement cannot force tentative promotion") {
    Tracker hybrid(3,17,16,1,0,100,2);hybrid.process(&seed,8000);
    auto intervening=ordinary(9);hybrid.process(&intervening,9000);
    const auto actual=hybrid.process(&empty,10000,[&](const std::string& id) {
      return std::vector<Tracker::Continuation>{fresh(id)};
    });
    REQUIRE(actual->get_n()==1);CHECK(actual->get_state(0)=="ASSOCIATED");
    CHECK(actual->get_current_source(0)==Track::Source::detector);
    CHECK(hybrid.frame_diagnostics().promotions==0);
    CHECK(hybrid.frame_diagnostics().independentCredits==0);
    CHECK(hybrid.frame_diagnostics().confirmationOverlapRejected==1);
    CHECK_FALSE(hybrid.consumedContinuations()[0].independentCredit);
    CHECK(hybrid.consumedContinuations()[0].state=="ASSOCIATED");
    CHECK_FALSE(hybrid.qualificationState()[0].confirmationVotes.back());
  }
  SECTION("A measured tentative still expires at the unchanged birth-inclusive N") {
    Tracker hybrid(3,3,3,1,0,100,2);hybrid.process(&seed,8000);hybrid.process(&empty,9000);
    const auto actual=hybrid.process(&empty,10000,[&](const std::string& id) {
      return std::vector<Tracker::Continuation>{fresh(id)};
    });
    CHECK(actual->get_n()==0);CHECK(hybrid.frame_diagnostics().tentativeExpired==1);
    CHECK(hybrid.frame_diagnostics().independentCredits==1);
    CHECK(hybrid.frame_diagnostics().promotions==0);
    REQUIRE(hybrid.consumedContinuations().size()==1);
    CHECK_FALSE(hybrid.consumedContinuations()[0].retained);
  }
  SECTION("Confirmed coasting recovery retains the existing identity") {
    Tracker hybrid(1,17,16,1,0,100,2);const auto original=hybrid.process(&seed,8000)->get_id(0);
    CHECK(hybrid.process(&empty,9000)->get_state(0)=="COASTING");
    const auto actual=hybrid.process(&empty,10000,[&](const std::string& id) {
      return std::vector<Tracker::Continuation>{fresh(id)};
    });
    CHECK(actual->get_id(0)==original);CHECK(actual->get_state(0)=="ACTIVE");
    CHECK(hybrid.frame_diagnostics().independentCredits==1);
    CHECK(hybrid.frame_diagnostics().promotions==0);
  }
  SECTION("Ordinary range-comb promotion exclusions also exclude hybrid seeds") {
    Tracker hybrid(2,17,16,1,0,100,2);
    Detection ambiguous({10,10},{0,10},{10,10});
    ambiguous.set_evidence({sourceEvidence(9,8,1),sourceEvidence(9,8,1)});
    hybrid.process(&ambiguous,8000);
    REQUIRE_FALSE(hybrid.qualificationState().empty());
    CHECK(hybrid.continuationSeeds().empty());calls=0;
    hybrid.process(&empty,10000,[&](const std::string& id) {
      ++calls;return std::vector<Tracker::Continuation>{fresh(id)};
    });
    CHECK(calls==0);CHECK(hybrid.frame_diagnostics().promotions==0);
  }
  SECTION("An ineligible stronger endpoint cannot hide a valid alternative") {
    Tracker control(1, 17, 16, 1, 0, 100, 2); control.process(&seed, 8000);
    const auto id = control.qualificationState().front().id;
    auto outside = fresh(id), inside = fresh(id);
    outside.measurement = Detection(100, 0, 100);
    outside.measurement.set_evidence(inside.measurement.get_evidence());
    outside.cell = 100; outside.endpointModel = 0;
    inside.cell = 10; inside.endpointModel = 1;
    const auto result = control.process(&empty, 10000, [&](const std::string&) {
      return std::vector<Tracker::Continuation>{outside, inside};
    });
    REQUIRE(control.consumedContinuations().size() == 1);
    const auto& consumed = control.consumedContinuations().front();
    CHECK(consumed.endpointModel == 1); CHECK(consumed.cell == 10);
    CHECK(consumed.delay == result->get_current(0).get_delay().front());
    CHECK(consumed.doppler == result->get_current(0).get_doppler().front());
    CHECK(control.frame_diagnostics().initiated == 0);
    CHECK(control.frame_diagnostics().promotions == 0);
    CHECK(control.frame_diagnostics().independentCredits == 1);
  }
  SECTION("Eligible endpoints use canonical distance then declared order without extra votes") {
    for (bool equalDistance : {false, true}) {
      Tracker control(1, 17, 16, 1, 0, 100, 2); control.process(&seed, 8000);
      const auto id = control.qualificationState().front().id;
      auto first = fresh(id), second = fresh(id);
      const auto evidence = first.measurement.get_evidence();
      first.measurement = Detection(9.75, 0, 100); first.measurement.set_evidence(evidence);
      second.measurement = Detection(equalDistance ? 10.25 : 10.125, 0, 10);
      second.measurement.set_evidence(evidence);
      first.cell = 9; first.endpointModel = 0; second.cell = 10; second.endpointModel = 1;
      control.process(&empty, 10000, [&](const std::string&) {
        return std::vector<Tracker::Continuation>{first, second};
      });
      REQUIRE(control.consumedContinuations().size() == 1);
      CHECK(control.consumedContinuations().front().endpointModel == (equalDistance ? 0 : 1));
      CHECK(control.frame_diagnostics().associations == 1);
      CHECK(control.frame_diagnostics().independentCredits == 1);
      CHECK(control.qualificationState()[0].confirmationVotes.back());
    }
  }
  SECTION("An oversized continuation list refuses all alternatives") {
    Tracker control(1, 17, 16, 1, 0, 100, 2); control.process(&seed, 8000);
    const auto result = control.process(&empty, 10000, [&](const std::string& id) {
      return std::vector<Tracker::Continuation>(Tracker::maximumContinuationCandidates + 1, fresh(id));
    });
    CHECK(control.consumedContinuations().empty());
    CHECK(result->get_current_source(0) == Track::Source::prediction);
    CHECK(control.frame_diagnostics().independentCredits == 0);
  }
  SECTION("Stale evidence missing ledger and absent or malformed cohorts all refuse") {
    for (uint32_t fault = 0; fault < 13; ++fault) {
      CAPTURE(fault);
      Tracker control(1, 17, 16, 1, 0, 100, 2);
      auto initial = seed;
      if (fault == 5) initial.set_evidence({});
      control.process(&initial, 8000);
      auto candidate = fresh(control.qualificationState().front().id);
      auto evidence = candidate.measurement.get_evidence();
      if (fault == 0) candidate.timestampMs = 9000;
      if (fault == 1) evidence[0].epoch = 10;
      if (fault == 2) { evidence[0] = sourceEvidence(9, 9, 2); evidence[0].bank = 5; }
      if (fault == 3) evidence[0].depth = 0;
      if (fault == 4) { auto duplicate = ordinary(10); control.process(&duplicate, 9000); }
      if (fault >= 6) {
        auto cohort = std::make_shared<blah2::integration::CausalContinuationCohort>(*candidate.cohort);
        if (fault == 7) cohort->plannedTrackIds = {"unplanned-track"};
        if (fault == 8) cohort->testPfa *= 2;
        if (fault == 9) { cohort->frozenSequence = 7; cohort->reserve(); }
        if (fault == 10) ++cohort->dueSequences[0];
        if (fault == 11) { cohort->spanSamples = 20; cohort->reserve(); }
        if (fault == 12) { cohort->plannedTrackIds.push_back(cohort->plannedTrackIds.front()); cohort->reserve(); }
        candidate.cohort = fault == 6 ? nullptr : cohort;
      }
      candidate.measurement.set_evidence(evidence);
      const auto result = control.process(&empty, 10000, [&](const std::string&) {
        return std::vector<Tracker::Continuation>{candidate};
      });
      REQUIRE(result->get_n() == 1);
      CHECK(result->get_current_source(0) == Track::Source::prediction);
      CHECK(control.frame_diagnostics().associations == 0);
      CHECK(control.frame_diagnostics().independentCredits == 0);
      CHECK(control.consumedContinuations().empty());
    }
  }
}

TEST_CASE("rolling causal continuations select one of six alternatives after an ordinary refresh", "[tracker][causal-continuation]")
{
  using Cohort = blah2::integration::CausalContinuationCohort;
  Tracker tracker(1, 17, 16, 1, 0, 100, 2);
  auto initial = temporalDetection(9, 8, 1);
  auto support = initial.get_evidence(); support[0].bank = 0; initial.set_evidence(support);
  auto tracks = tracker.process(&initial, 8000);
  const auto id = tracks->get_id(0);
  auto refreshed = temporalDetection(9, 15, 1);
  support = refreshed.get_evidence(); support[0].bank = 0; refreshed.set_evidence(support);
  tracker.process(&refreshed, 15000);
  std::vector<Tracker::Continuation> choices;
  for (uint8_t depth : {uint8_t(2), uint8_t(4), uint8_t(8)}) for (uint32_t model : {0u, 1u}) {
    auto evidence = sourceEvidence(9, 16, depth); evidence.bank = depth == 2 ? 5 : depth == 4 ? 6 : 7;
    Detection measured(depth == 8 && model == 1 ? 10. : 10.25, 0, 20);
    measured.set_evidence({evidence});
    auto cohort = std::make_shared<Cohort>(); cohort->epoch = 9; cohort->frozenSequence = 16 - depth;
    cohort->plannedTrackIds = {id}; cohort->spanSamples = cohort->hopSamples = 10;
    cohort->familyPfa = .01 / 4; cohort->reserve();
    choices.push_back({measured, cohort->frozenSequence, 16000, 0, uint64_t(depth * 2 + model), model, cohort});
  }
  REQUIRE(choices.size() == 6);
  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});
  tracks = tracker.process(&empty, 16000, [&](const std::string&) { return choices; });
  REQUIRE(tracker.consumedContinuations().size() == 1);
  const auto consumed = tracker.consumedContinuations().front();
  CHECK(consumed.evidence.depth == 8); CHECK(consumed.endpointModel == 1);
  CHECK(consumed.frozenSequence == 8); CHECK(consumed.evidence.newestSequence == 16);
  CHECK(consumed.evidence.sequences[7] == 9); // Ordinary15 overlap is an update, never a vote.
  CHECK(consumed.cohort->reservedTrials == 6);
  CHECK(tracks->get_current_source(0) == Track::Source::detector);
  CHECK(tracker.frame_diagnostics().associations == 1);
  CHECK(tracker.frame_diagnostics().initiated == 0); CHECK(tracker.frame_diagnostics().promotions == 0);
  CHECK(tracker.frame_diagnostics().independentCredits == 0); CHECK(tracker.frame_diagnostics().creditedCpis == 0);
  CHECK_FALSE(tracker.qualificationState()[0].confirmationVotes.back());
  for (auto& candidate : choices) candidate.timestampMs = 17000;
  tracker.process(&empty, 17000, [&](const std::string&) { return choices; });
  CHECK(tracker.consumedContinuations().empty()); // Same coherent endpoint cannot be consumed twice.

  // Raw overlap: H=2 requires first support at freeze+2, not freeze+1.
  Tracker overlap(1, 17, 16, 1, 0, 100, 2); overlap.process(&initial, 8000);
  auto malformed = choices.back(); malformed.timestampMs = 16000;
  auto cohort = std::make_shared<Cohort>(*malformed.cohort);
  cohort->plannedTrackIds = {overlap.qualificationState()[0].id};
  cohort->spanSamples = 20; cohort->reserve(); malformed.cohort = cohort;
  overlap.process(&empty, 16000, [&](const std::string&) { return std::vector<Tracker::Continuation>{malformed}; });
  CHECK(overlap.consumedContinuations().empty());
}

TEST_CASE("coherent reinforcement refuses stale malformed and nonaccepted support", "[tracker][lineage][reinforcement]")
{
  auto primary = sourceEvidence(17, 8, 1); primary.bank = 0;
  auto source = sourceEvidence(17, 8, 8); source.bank = 7;
  for (const double ratio : {0., 1., std::numeric_limits<double>::infinity(), std::nan("")})
    REQUIRE_FALSE(Detection::reinforce_current(primary, source, ratio, 0, 10, 1, 0));
  auto wrong = source; wrong.epoch++;
  REQUIRE_FALSE(Detection::reinforce_current(primary, wrong, 2, 0, 10, 1, 0));
  wrong = source; wrong.newestSequence++;
  REQUIRE_FALSE(Detection::reinforce_current(primary, wrong, 2, 0, 10, 1, 0));
  wrong = source; wrong.sequences[3] = wrong.sequences[2];
  REQUIRE_FALSE(Detection::reinforce_current(primary, wrong, 2, 0, 10, 1, 0));
  wrong = source; wrong.bank = 6;
  REQUIRE_FALSE(Detection::reinforce_current(primary, wrong, 2, 0, 10, 1, 0));
  REQUIRE_FALSE(Detection::reinforce_current(primary, source, 2, 0, 10, 512, 0));
  REQUIRE_FALSE(Detection::reinforce_current(primary, source, 2, 0, 10, 1, 16));
  auto temporal = sourceEvidence(17, 8, 2);
  REQUIRE_FALSE(Detection::reinforce_current(temporal, source, 2, 0, 10, 1, 0));
  REQUIRE_FALSE(primary.coherentReinforcement);
  auto boundary = primary;
  const double justAccepted = std::nextafter(1., 2.);
  REQUIRE(Detection::reinforce_current(boundary, source, justAccepted, 0, 10, 1, 0));
  Detection edge(10, 0, 10); edge.set_evidence({boundary});
  rapidjson::Document boundaryJson; boundaryJson.Parse(edge.to_json(1000).c_str());
  REQUIRE(std::stod(boundaryJson["evidence"][0]["coherent_reinforcement"][0]
    ["cut_to_threshold_exact"].GetString()) == justAccepted);
  REQUIRE(Detection::reinforce_current(primary, source, 2, 0, 10, 1, 0));
  const auto original = primary.coherentReinforcement;
  REQUIRE_FALSE(Detection::reinforce_current(primary, source, 1.5, 0, 11, 1, 0));
  REQUIRE(primary.coherentReinforcement == original);
  REQUIRE(Detection::reinforce_current(primary, source, 3, 0, 11, 1, 0));
  REQUIRE(original->families[2].column == 10); // Copy-on-write immutable track history.
  REQUIRE(primary.coherentReinforcement->families[2].column == 11);
  auto corrupt = std::make_shared<Detection::CoherentReinforcement>(*primary.coherentReinforcement);
  corrupt->families[2].lineage.epoch++;
  primary.coherentReinforcement = corrupt;
  REQUIRE(Detection::valid_evidence(primary)); // Bad support cannot weaken primary fallback.
  REQUIRE_FALSE(Detection::valid_coherent_reinforcement(primary));
  REQUIRE_FALSE(Detection::reinforce_current(primary, source, 4, 0, 10, 1, 0));
  Detection measured(10, 0, 10); measured.set_evidence({primary});
  rapidjson::Document json; json.Parse(measured.to_json(1000).c_str());
  REQUIRE_FALSE(json["evidence"][0].HasMember("coherent_reinforcement"));
}

TEST_CASE("Temporal detector windows receive one disjoint confirmation vote", "[tracker][lineage]")
{
  for(const uint8_t depth:{uint8_t(2),uint8_t(4),uint8_t(8)}) {
    Tracker tracker(2,2*depth+1,2*depth,1,0,100,2);
    auto seed=temporalDetection(0,depth,depth);
    auto tracks=tracker.process(&seed,1000*depth);
    REQUIRE(tracks->get_n()==1);
    CHECK(tracks->get_state(0)=="TENTATIVE");
    for(uint64_t sequence=depth+1;sequence<2*depth;++sequence) {
      auto overlap=temporalDetection(0,sequence,depth);
      tracks=tracker.process(&overlap,sequence*1000);
      REQUIRE(tracks->get_n()==1);
      CHECK(tracks->get_state(0)!="ACTIVE");
      CHECK(tracks->get_nAssociated(0)==sequence-depth+1);
      CHECK(tracker.frame_diagnostics().pairLineageRejected==0);
      CHECK(tracker.frame_diagnostics().independentCredits==0);
      CHECK(tracker.frame_diagnostics().confirmationOverlapRejected==1);
    }
    auto independent=temporalDetection(0,2*depth,depth);
    tracks=tracker.process(&independent,2*depth*1000);
    REQUIRE(tracks->get_n()==1);
    CHECK(tracks->get_state(0)=="ACTIVE");
    CHECK(tracks->get_nAssociated(0)==depth+1u);
    CHECK(tracker.frame_diagnostics().creditedCpis==depth);
    CHECK(tracker.frame_diagnostics().confirmationOverlapRejected==0);
    tracker.process(&independent,(2*depth+1)*1000);
    CHECK(tracker.frame_diagnostics().noOp);
    auto changedEpoch=temporalDetection(1,depth,depth);
    tracks=tracker.process(&changedEpoch,(2*depth+2)*1000);
    REQUIRE(tracks->get_n()==1);
    CHECK(tracks->get_state(0)=="TENTATIVE");
    CHECK(tracker.frame_diagnostics().lineageResets==1);
    tracks=tracker.process(&seed,(2*depth+3)*1000);
    REQUIRE(tracks->get_n()==1);
    CHECK(tracker.frame_diagnostics().lineageResets==1); // Epoch zero is a real reset destination.
    tracker.reset();
    tracks=tracker.process(&seed,(2*depth+4)*1000);
    CHECK(tracks->get_nAssociated(0)==1);
  }
}

TEST_CASE("Overlapping temporal detections retain one operational track", "[tracker][lineage][continuity]")
{
  // The live failure is an 85-CPI detection run broken into measured islands.
  // Confirmation still needs four disjoint windows; later overlapping windows
  // are measurements, not additional independent confirmation votes.
  for(const uint8_t depth:{uint8_t(1),uint8_t(2),uint8_t(4),uint8_t(8)}) {
    Tracker tracker(4,25,7,.5,10,125,.589,5,true);
    unsigned active=0,run=0,longest=0,credits=0,reacquisitions=0;
    std::string id;std::unique_ptr<Track> tracks;
    for(uint64_t frame=0;frame<85;++frame) {
      Detection detected(200-.589*40*.5*frame/125,40,10);
      detected.set_evidence({sourceEvidence(1,depth+frame,depth)});
      tracks=tracker.process(&detected,1000+500*frame);
      REQUIRE(tracks->get_n()==1);
      if(frame==0)id=tracks->get_id(0);
      REQUIRE(tracks->get_id(0)==id);
      credits+=tracker.frame_diagnostics().independentCredits;
      const bool measured=tracks->get_state(0)=="ACTIVE"&&
        tracks->get_current_source(0)==Track::Source::detector;
      if(measured){if(!run&&active)++reacquisitions;++active;++run;longest=std::max(longest,run);}
      else run=0;
      if(frame<3u*depth)CHECK_FALSE(measured);
    }
    std::cout<<"temporal_continuity depth="<<unsigned(depth)<<" detections=85 active="<<active
      <<" longest="<<longest<<" reacquisitions="<<reacquisitions<<" credits="<<credits<<'\n';
    CHECK(credits==1u+84u/depth);
    CHECK(tracks->get_nAssociated(0)==85);
    CHECK(active==85-3u*depth);
    CHECK(longest==active);
    CHECK(reacquisitions==0);
  }
}

TEST_CASE("Independent credit cannot let a younger track steal an overlapping measurement", "[tracker][lineage][continuity]")
{
  // N62F's established track coasted while a younger tentative track claimed
  // the same in-gate depth-two candidate using its different credit history.
  Tracker tracker(2,5,3,.5,8,125,.589,5,true);
  std::unique_ptr<Track> tracks;
  for(uint64_t frame=0;frame<4;++frame) {
    const double delay=200-.589*40*.5*frame/125;
    Detection detected=frame==1?Detection({delay,delay},{40,48},{10,10}):Detection(delay,40,10);
    detected.set_evidence(std::vector<Detection::Evidence>(frame==1?2:1,sourceEvidence(1,frame+2,2)));
    tracks=tracker.process(&detected,1000+500*frame);
  }
  REQUIRE(tracks->get_n()==2);
  CHECK(tracks->get_id(0)=="0000");
  CHECK(tracks->get_state(0)=="ACTIVE");
  CHECK(tracks->get_current_source(0)==Track::Source::detector);
  CHECK(tracks->get_nAssociated(0)==4);
  CHECK(tracks->get_nAssociated(1)==1);
  CHECK(tracker.frame_diagnostics().independentCredits==0);
}

TEST_CASE("Private qualification budgets real confirmed tracks and resets", "[tracker][lineage][startup]")
{
  using blah2::resident::Qualification;
  for(const uint8_t depth:{uint8_t(1),uint8_t(2),uint8_t(4),uint8_t(8)})
    for(const uint32_t minimum:{1u,2u,3u,1u+254u/depth}) {
      const uint32_t window=tracker_confirmation::confirmationMinimumWindow(minimum,depth);
      const uint32_t due=Qualification::confirmationFrame(depth,minimum);
      Tracker tracker(minimum,window,depth-1,1,0,100,2);
      for(uint64_t epoch=0;epoch<2;++epoch) {
        tracker.reset();
        Qualification gate(Qualification::startupCount(8,depth,minimum,window,depth-1),depth);
        uint32_t frames=0;
        gate.prepareStartup([&](uint32_t frame){
          ++frames;
          // Hold the first candidate until its entire configured support is
          // positive. This prevents shallower/earlier hits masking the bound.
          const bool positive=frame>=depth,mature=frame+1>=2u*depth;
          Detection detection=mature?temporalDetection(epoch,frame+1,depth):
            Detection(std::vector<double>{},std::vector<double>{},std::vector<double>{});
          const auto tracks=tracker.process(&detection,1000ULL*(frame+1));
          rapidjson::Document product;product.Parse(tracks->to_json(frame+1).c_str());
          REQUIRE_FALSE(product.HasParseError());
          uint64_t confirmed=0;
          for(const auto& item:product["data"].GetArray()) {
            const std::string state=item["state"].GetString();
            if(state=="ACTIVE"||state=="COASTING")++confirmed;
          }
          CHECK(confirmed==uint64_t(frame+1>=due));
          if(frame+1==2u*depth&&minimum>1) {
            CHECK(product["n"].GetUint64()==1);
            CHECK(product["data"].Empty());
          }
          gate.control(positive,positive?mature:frame+1>=depth,
            detection.get_nDetections(),product["n"].GetUint64(),confirmed,true,frame+1>=due);
          gate.checked(Qualification::reference);gate.checked(Qualification::filtered);
          gate.checked(Qualification::maps);gate.checkedProducts(std::min(frame+1,uint32_t(depth)));
        },[]{},[&]{gate.requireControls();tracker.reset();});
        CHECK(frames==std::max(8u+depth-1,due));
        Detection empty(std::vector<double>{},std::vector<double>{},std::vector<double>{});
        CHECK(tracker.process(&empty,1000)->get_n()==0);
      }
    }
}

TEST_CASE("Mixed depth evidence shares one disjoint ledger", "[tracker][lineage]")
{
  Tracker tracker(3,20,20,1,0,100,2);
  auto seed=temporalDetection(0,2,2);tracker.process(&seed,2000);
  auto overlap4=temporalDetection(0,4,4);
  auto tracks=tracker.process(&overlap4,4000);
  CHECK(tracker.frame_diagnostics().independentCredits==0);
  CHECK(tracks->get_nAssociated(0)==2);
  auto fresh4=temporalDetection(0,6,4);tracks=tracker.process(&fresh4,6000);
  CHECK(tracks->get_nAssociated(0)==3);
  auto overlap8=temporalDetection(0,10,8);tracks=tracker.process(&overlap8,10000);
  CHECK(tracker.frame_diagnostics().independentCredits==0);
  CHECK(tracks->get_nAssociated(0)==4);
  auto fresh8=temporalDetection(0,14,8);tracks=tracker.process(&fresh8,14000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracks->get_state(0)=="ACTIVE");
  CHECK(tracks->get_nAssociated(0)==5);
  CHECK(tracker.frame_diagnostics().creditedCpis==8);
}

TEST_CASE("Explicit lineage reset reports the next frame once", "[tracker][lineage]")
{
  Tracker tracker(1,1,3,1,0,100,2);
  Detection value(10,0,10),none(std::vector<double>{},std::vector<double>{},std::vector<double>{});
  tracker.process(&value,1000);
  tracker.reset(true);
  CHECK(tracker.process(&none,0)->get_n()==0);
  CHECK(tracker.frame_diagnostics().lineageResets==1);
  tracker.process(&none,0);
  CHECK(tracker.frame_diagnostics().noOp);
  CHECK(tracker.frame_diagnostics().lineageResets==0);
}

TEST_CASE("Missing or malformed lineage cannot bypass an initialized ledger", "[tracker][lineage]")
{
  Tracker tracker(2,8,8,1,0,100,2);
  auto seed=temporalDetection(0,2,2);
  tracker.process(&seed,2000);
  Detection stripped(10,0,10);
  auto tracks=tracker.process(&stripped,3000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracks->get_nAssociated(0)==1);
  CHECK(tracker.frame_diagnostics().pairLineageRejected==1);
  auto malformed=temporalDetection(1,3,2);
  auto evidence=sourceEvidence(1,3,2);evidence.depth=3;
  malformed.set_evidence({evidence});
  tracks=tracker.process(&malformed,4000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracker.frame_diagnostics().lineageResets==0);
  auto fresh=temporalDetection(0,4,2);
  tracks=tracker.process(&fresh,5000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracks->get_state(0)=="ACTIVE");
  CHECK(tracks->get_nAssociated(0)==2);
  Detection mixed({30,10},{10,0},{10,10});
  mixed.set_evidence({sourceEvidence(0,5,2),sourceEvidence(0,4,2)});
  tracks=tracker.process(&mixed,6000);
  REQUIRE(tracks->get_n()==2);
  CHECK(tracks->get_state(0)=="COASTING");
  CHECK(tracks->get_nAssociated(0)==2);
  CHECK(tracker.frame_diagnostics().pairLineageRejected==1);
  CHECK(tracker.frame_diagnostics().birthLineageRejected==1);
  rapidjson::Document mixedProduct;mixedProduct.Parse(tracks->to_json(6000).c_str());
  REQUIRE(mixedProduct["data"].Size()==1);
  CHECK_FALSE(mixedProduct["data"][0].HasMember("measurement_evidence"));
}

TEST_CASE("Disabled recovery preserves ordinary seed and M of N promotion", "[tracker][lineage]")
{
  Detection value(10,0,10);
  Tracker immediate(1,1,3,1,0,100,2);
  auto tracks=immediate.process(&value,1000);
  REQUIRE(tracks->get_n()==1);
  CHECK(tracks->get_state(0)=="ACTIVE");
  CHECK(tracks->get_nUpdates(0)==1);
  Tracker ordinary(2,4,3,1,0,100,2);
  tracks=ordinary.process(&value,1000);
  CHECK(tracks->get_state(0)=="TENTATIVE");
  tracks=ordinary.process(&value,2000);
  CHECK(tracks->get_state(0)=="ACTIVE");
  CHECK(tracks->get_nAssociated(0)==2);
  CHECK(ordinary.frame_diagnostics().independentCredits==0);
}

TEST_CASE("Malformed temporal lineage cannot create tracks", "[tracker][lineage]")
{
  for(const uint8_t depth:{uint8_t(0),uint8_t(3),uint8_t(9)}) {
    Tracker tracker(1,1,3,1,0,100,2);
    Detection value(10,0,10);
    auto evidence=sourceEvidence(0,8,2);evidence.depth=depth;
    value.set_evidence({evidence});
    CHECK(tracker.process(&value,1000)->get_n()==0);
    CHECK(tracker.frame_diagnostics().birthLineageRejected==1);
  }
  Tracker tracker(1,1,3,1,0,100,2);
  Detection value(10,0,10);
  auto evidence=sourceEvidence(0,8,4);evidence.sequences[2]=8;
  value.set_evidence({evidence});
  CHECK(tracker.process(&value,1000)->get_n()==0);
}

TEST_CASE("Shared stationary policy quarantines persistent cells and preserves distant targets", "[tracker][stationary]")
{
  TrackerRecoveryConfig config;config.stationaryClutter=true;config.persistenceCpis=2;
  config.maximumDopplerHz=2;config.maximumStationaryCells=128;
  Tracker tracker(1,3,4,1,0,100,2,-100,false,{},true,9.210340371976184,{},config);
  Detection stationary(10,0,10);
  REQUIRE(tracker.process(&stationary,1000)->get_nState("ACTIVE")==1);
  tracker.process(&stationary,2000);
  auto tracks=tracker.process(&stationary,3000);
  CHECK(tracks->get_nState("ACTIVE")==0);
  CHECK(tracker.frame_diagnostics().stationaryQuarantined==1);
  Detection mixture({10,100},{0,20},{10,10});
  tracks=tracker.process(&mixture,4000);
  CHECK(tracker.frame_diagnostics().stationaryQuarantined==1);
  CHECK(tracker.frame_diagnostics().stationaryBirthRejected==0);
  CHECK(tracks->get_nState("ACTIVE")==1);
  CHECK(tracker.frame_diagnostics().stationaryCells<=128);
  tracker.reset();
  CHECK(tracker.process(&stationary,5000)->get_nState("ACTIVE")==1);
}

TEST_CASE("Shared stationary occupancy has an explicit bounded capacity", "[tracker][stationary]")
{
  TrackerRecoveryConfig config;config.stationaryClutter=true;config.persistenceCpis=2;
  config.maximumStationaryCells=1;
  Tracker tracker(2,3,3,1,0,100,2,-100,false,{},true,9.210340371976184,{},config);
  Detection value({10,100},{0,20},{10,10});
  tracker.process(&value,1000);
  CHECK(tracker.frame_diagnostics().stationaryCells==1);
  CHECK(tracker.frame_diagnostics().stationaryCapacityRejected>0);
}

TEST_CASE("Stationary capacity pressure cannot quarantine established tracks", "[tracker][stationary]")
{
  TrackerRecoveryConfig config;config.stationaryClutter=true;config.persistenceCpis=2;
  config.maximumStationaryCells=54;
  Tracker tracker(1,5,5,1,0,100,2,-100,false,{},true,9.210340371976184,{},config);
  Detection targets({10,100},{0,20},{10,10});
  REQUIRE(tracker.process(&targets,1000)->get_nState("ACTIVE")==2);
  auto tracks=tracker.process(&targets,2000);
  REQUIRE(tracks->get_n()==2);
  CHECK(tracks->get_nState("ACTIVE")==2);
  CHECK(tracker.frame_diagnostics().associations==2);
  CHECK(tracker.frame_diagnostics().stationaryQuarantined==0);
  Detection distant(1000,0,10);
  tracker.process(&distant,3000);
  CHECK(tracker.frame_diagnostics().stationaryBirthRejected==0);
  CHECK(tracker.frame_diagnostics().stationaryBirthCapacityRejected==1);
}

TEST_CASE("Stationary decay frees admission capacity before processing the frame", "[tracker][stationary]")
{
  TrackerRecoveryConfig config;config.stationaryClutter=true;config.persistenceCpis=2;
  config.maximumStationaryCells=27;
  Tracker tracker(1,5,5,1,0,100,2,7,false,{},true,9.210340371976184,{},config);
  Detection weak(10,0,6),none(std::vector<double>{},std::vector<double>{},std::vector<double>{});
  REQUIRE(tracker.process(&weak,1000)->get_n()==0);
  CHECK(tracker.frame_diagnostics().stationaryCells==27);
  for(uint64_t time=2000;time<=5000;time+=1000)tracker.process(&none,time);
  Detection distant(1000,0,10);
  CHECK(tracker.process(&distant,6000)->get_nState("ACTIVE")==1);
  CHECK(tracker.frame_diagnostics().stationaryBirthCapacityRejected==0);
}

TEST_CASE("Repeated empty-track timestamps cannot teach stationary occupancy", "[tracker][stationary]")
{
  TrackerRecoveryConfig config;config.stationaryClutter=true;config.persistenceCpis=2;
  Tracker tracker(1,5,5,1,0,100,2,7,false,{},true,9.210340371976184,{},config);
  Detection weak(10,0,6),strong(10,0,10);
  REQUIRE(tracker.process(&weak,1000)->get_n()==0);
  tracker.process(&weak,1000);
  CHECK(tracker.frame_diagnostics().noOp);
  CHECK(tracker.frame_diagnostics().stationaryCells==27);
  tracker.process(&weak,999);
  CHECK(tracker.frame_diagnostics().noOp);
  CHECK(tracker.process(&strong,2000)->get_n()==0);
  CHECK(tracker.frame_diagnostics().stationaryBirthRejected==1);
}

TEST_CASE("One detection cannot update two tracks", "[tracker]")
{
  Tracker tracker(1, 2, 5, 1, 0, 100, 2);
  Detection first({20, 20.5}, {-10, -10}, {1, 1});
  tracker.process(&first, 1000);
  Detection next(20.3, -10, 2);
  const auto tracks = tracker.process(&next, 2000);
  REQUIRE(tracks->get_n() == 2);
  CHECK(tracks->get_nState("ACTIVE") == 1);
  CHECK(tracks->get_nInactive(0) + tracks->get_nInactive(1) == 1);
}

TEST_CASE("Established association uses the normalized resolution gate", "[tracker][association]")
{
  Tracker normalized(1, 2, 5, 1, 0, 100, 2, -100, false, {}, true);
  Tracker legacy(1, 2, 5, 1, 0, 100, 2, -100, false, {}, false);
  Detection seed(20, 0, 8);
  normalized.process(&seed, 1000);
  legacy.process(&seed, 1000);
  Detection twoDelayBinsAway(22, 0, 8);
  const auto normalizedTracks = normalized.process(&twoDelayBinsAway, 2000);
  const auto legacyTracks = legacy.process(&twoDelayBinsAway, 2000);
  REQUIRE(normalizedTracks->get_n() == 1);
  CHECK(normalizedTracks->get_nAssociated(0) == 2);
  CHECK(normalized.frame_diagnostics().associations == 1);
  REQUIRE(legacyTracks->get_n() == 2);
  CHECK(legacyTracks->get_nAssociated(0) == 1);
  CHECK(legacy.frame_diagnostics().pairDelayRejected == 1);
}

TEST_CASE("Adaptive gate widens only the first association", "[tracker]")
{
  Tracker tracker(2, 3, 5, 1, 5, 100, 2, -100, true);
  Detection first(20, 0, 8);
  tracker.process(&first, 1000);
  Detection estimating(20, 5, 8);
  auto tracks = tracker.process(&estimating, 2000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nAssociated(0) == 2);

  // The track now has an acceleration estimate. A measurement inside the
  // former wide envelope but outside the normal one-bin gate must not steal
  // the mature track; it starts an independent candidate instead.
  Detection outsideMatureGate(20, 15, 8);
  tracks = tracker.process(&outsideMatureGate, 3000);
  REQUIRE(tracks->get_n() == 2);
  CHECK(tracks->get_nAssociated(0) == 2);
  CHECK(tracks->get_nInactive(0) == 1);
  CHECK(tracks->get_current(0).get_doppler().front() == 10);
}

TEST_CASE("Initiation multiplicity shares exact floating point operation order", "[tracker]")
{
  CHECK(Tracker::initiationMultiplicity(.3, 11.11111111111111, false) == 3);
  CHECK(Tracker::initiationMultiplicity(.6, 2.7777777777777777, false) == 3);
  CHECK(Tracker::initiationMultiplicity(.5, 10, true) == 1);
}

TEST_CASE("Equal-area normalized gate matches legacy geometric area", "[tracker][association]")
{
  constexpr double equalRectangleAreaNis = 4.0 / 3.14159265358979323846;
  Tracker equalArea(1, 2, 5, 1, 0, 100, 2, -100, false, {}, true,
    equalRectangleAreaNis);
  Detection seed(20, 0, 8);
  equalArea.process(&seed, 1000);
  Detection outsideEqualArea(22, 0, 8);
  const auto tracks = equalArea.process(&outsideEqualArea, 2000);
  REQUIRE(tracks->get_n() == 2);
  CHECK(equalArea.frame_diagnostics().associations == 0);
}

TEST_CASE("Shared adaptive association fits one physical acceleration and strict boundaries", "[tracker][association]")
{
  using tracker_association::associationDecision;
  const auto gate=[](double delay,double doppler,double span=8.) {
    return associationDecision(delay,doppler,0,0,.5,true,.5,span,.125,true,9.210340371976184);
  };
  CHECK(gate(-1,4).accepted);
  CHECK(gate(-1,4).distance==0);
  // The normalized measurement ellipse remains active while acceleration is
  // fitted. Previously this path silently collapsed to a one-cell rectangle,
  // fragmenting noisy temporal detections into new tentative tracks.
  CHECK(gate(1.5,4).accepted);
  CHECK_FALSE(gate(4,0).accepted);
  CHECK_FALSE(gate(0,12).accepted);
  CHECK(gate(0,0,0).accepted); // Zero span is a singleton, not an empty interval.
  CHECK(gate(1,0,0).accepted);
  CHECK(gate(0,2,0).accepted);
  CHECK_FALSE(gate(4,0,0).accepted);
  CHECK_FALSE(associationDecision(1.5,4,0,0,.5,true,.5,8,.125,false,
    9.210340371976184).accepted);
  CHECK(associationDecision(2,0,0,0,1,false,1,0,0,true,4).accepted);
  CHECK_FALSE(associationDecision(std::nextafter(2.,3.),0,0,0,1,false,1,0,0,true,4).accepted);
  CHECK_FALSE(gate(std::numeric_limits<double>::infinity(),0).valid);
}

TEST_CASE("Shared spatial association checks all peaks and circular tolerance", "[tracker][association]")
{
  using tracker_association::spatialCompatible;
  const uint32_t multiple=0x80000000u|1u|(17u<<7u)|(33u<<14u);
  CHECK(spatialCompatible(multiple,5,12,4,0));
  CHECK(spatialCompatible(multiple,9,12,4,0));
  CHECK_FALSE(spatialCompatible(multiple,3,12,4,1));
  CHECK(spatialCompatible(12,1,12,4,1));
  CHECK_FALSE(spatialCompatible(12,2,12,4,1));
  CHECK(spatialCompatible(0,8,12,4,0));
  CHECK(spatialCompatible(1,8,12,4,UINT32_MAX));
  for(uint32_t beams:{4u,12u,24u})for(uint32_t a=1;a<=beams;++a)
    for(uint32_t b=1;b<=beams;++b)for(uint32_t tolerance:{0u,1u,2u}) {
      const uint32_t distance=a>b?a-b:b-a;
      const bool expected=std::min(distance,beams-distance)<=tolerance;
      CHECK(spatialCompatible(a,b,beams,4,tolerance)==expected);
      const uint32_t fine=0x80000000u|((a-1)*4+1);
      CHECK(spatialCompatible(fine,b,beams,4,tolerance)==expected);
    }
}

TEST_CASE("Beam-aware shared tracker retains accepted spatial history through coast and reset", "[tracker][association]")
{
  Tracker tracker(2,5,5,.5,0,100,1,5,false,{},false);
  tracker.configureSpatialAssociation(12,4,0);
  Detection seed(20,0,8);seed.set_spatial({0x80000000u|1u|(17u<<7u)});
  auto tracks=tracker.process(&seed,1000);const auto id=tracks->get_id(0);
  Detection secondary(20,0,8);secondary.set_spatial({5});
  tracks=tracker.process(&secondary,1500);
  REQUIRE(tracks->get_n()==1);CHECK(tracks->get_state(0)=="ACTIVE");
  CHECK(tracker.spatialForTrack(id)==5);
  Detection empty(std::vector<double>{},std::vector<double>{},std::vector<double>{});
  tracks=tracker.process(&empty,2000);CHECK(tracker.spatialForTrack(id)==5);
  Detection incompatible(20,0,4);incompatible.set_spatial({1});
  tracks=tracker.process(&incompatible,2500);
  REQUIRE(tracks->get_n()==1);CHECK(tracks->get_nInactive(0)==2);
  CHECK(tracker.frame_diagnostics().pairSpatialRejected==1);
  CHECK(tracker.spatialForTrack(id)==5);
  Detection missing(20,0,8);
  CHECK_THROWS_AS(tracker.process(&missing,3000),std::invalid_argument);
  incompatible.set_spatial({13});CHECK_THROWS_AS(tracker.process(&incompatible,3000),std::invalid_argument);
  tracker.reset();CHECK(tracker.spatialForTrack(id)==0);
  CHECK_THROWS_AS(tracker.process(&missing,3000),std::invalid_argument);
  CHECK(tracker.process(&seed,3000)->get_n()==1);
}

TEST_CASE("Birth exclusivity runs after full association", "[tracker][birth]")
{
  BirthExclusivityConfig exclusive{true, 1.0, 1.0};
  Tracker tracker(1, 2, 5, 1, 0, 100, 2, -100, false, {}, false,
    9.210340371976184, exclusive);
  Detection seed(20, 0, 8);
  tracker.process(&seed, 1000);
  Detection next({20, 20.5}, {0, 0}, {8, 12});
  const auto tracks = tracker.process(&next, 2000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nAssociated(0) == 2);
  CHECK(tracker.frame_diagnostics().associations == 1);
  CHECK(tracker.frame_diagnostics().birthExclusiveRejected == 1);
}

TEST_CASE("Coasting predictions do not become measured associations", "[tracker]")
{
  Tracker tracker(2, 4, 10, .5, 10, 1000, .5, -100, true);
  Detection seed(10, 20, 12);
  auto tracks = tracker.process(&seed, 1000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nAssociated(0) == 1);
  CHECK(tracks->get_nUpdates(0) == 1);

  Detection none(std::vector<double>{}, std::vector<double>{},
    std::vector<double>{});
  tracks = tracker.process(&none, 1500);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nAssociated(0) == 1);
  CHECK(tracks->get_nUpdates(0) == 2);

  tracks = tracker.process(&none, 2000);
  REQUIRE(tracks->get_n() == 1);
  CHECK(tracks->get_nAssociated(0) == 1);
  CHECK(tracks->get_nUpdates(0) == 3);
}

TEST_CASE("Coherent continuation fine Doppler and chirp feedback locks turning track acceleration",
  "[tracker][causal-continuation][coherent-feedback]")
{
  using Cohort = blah2::integration::CausalContinuationCohort;
  constexpr double cpi = 0.5;
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 509000000.0;
  constexpr double d0 = 100.0;
  constexpr double f0 = 100.0;
  constexpr double trueChirpHzS = -1.85;
  constexpr double coarseBiasHz = 1.2;

  const auto trueDopplerAt = [&](double tSec) {
    return f0 + trueChirpHzS * tSec;
  };
  const auto trueDelayAt = [&](double tSec) {
    return d0 - lambda * (f0 * tSec + 0.5 * trueChirpHzS * tSec * tSec) / rangeRes;
  };
  const auto makeOrdinary = [&](uint64_t seq, double delay, double doppler) {
    Detection det(delay, doppler, 12.0);
    auto ev = sourceEvidence(9, seq, 1);
    ev.bank = 0;
    det.set_evidence({ev});
    return det;
  };
  const auto makeContinuation = [&](const std::string& id, double delay, double doppler,
                                    bool hasChirp, double chirpHzS) {
    Detection measured(delay, doppler, 14.0);
    auto ev = sourceEvidence(9, 4, 2);
    ev.bank = 5;
    measured.set_evidence({ev});
    auto cohort = std::make_shared<Cohort>();
    cohort->epoch = 9;
    cohort->frozenSequence = 2;
    cohort->plannedTrackIds = {id};
    cohort->spanSamples = cohort->hopSamples = 10;
    cohort->familyPfa = 0.01 / 4.0;
    cohort->reserve();
    Tracker::Continuation cont{measured, 2, 2500, 0, 0, 1, cohort,
      chirpHzS, 0.0, hasChirp, chirpHzS};
    return cont;
  };

  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});

  const auto runScenario = [&](bool hasChirp, double chirpHzS) {
    Tracker tracker(2, 17, 16, cpi, 10.0, rangeRes, lambda, 7.0, true);
    auto det1 = makeOrdinary(1, trueDelayAt(0.0), trueDopplerAt(0.0));
    REQUIRE(tracker.process(&det1, 1000)->get_n() == 1);
    // CPI 2 coarse 2 Hz bin centroid is biased by +1.2 Hz relative to true Doppler.
    auto det2 = makeOrdinary(2, trueDelayAt(0.5), trueDopplerAt(0.5) + coarseBiasHz);
    auto confirmed = tracker.process(&det2, 1500);
    REQUIRE(confirmed->get_n() == 1);
    REQUIRE(confirmed->get_state(0) == "ACTIVE");
    REQUIRE(tracker.continuationSeeds().size() == 1);

    // CPI 3 misses ordinary detection -> track coasts.
    REQUIRE(tracker.process(&empty, 2000)->get_state(0) == "COASTING");

    // CPI 4 consumes disjoint depth-2 continuation at exact fine Doppler/delay.
    auto recovered = tracker.process(&empty, 2500, [&](const std::string& id) {
      return std::vector<Tracker::Continuation>{
        makeContinuation(id, trueDelayAt(1.5), trueDopplerAt(1.5), hasChirp, chirpHzS)};
    });
    REQUIRE(recovered->get_n() == 1);
    REQUIRE(recovered->get_state(0) == "ACTIVE");
    REQUIRE(recovered->get_current_source(0) == Track::Source::detector);
    REQUIRE(tracker.consumedContinuations().size() == 1);
    return std::make_pair(std::move(tracker), std::move(recovered));
  };

  const double expectedNextDoppler = trueDopplerAt(2.0); // 96.30 Hz
  // Legacy finite difference against biased CPI 2 centroid over 1.0 s elapsed time:
  // (f_true(1.5) - (f_true(0.5) + 1.2)) / 1.0 = -1.85 - 1.2 = -3.05 Hz/s.
  const double expectedLegacyAcc = (trueDopplerAt(1.5) - (trueDopplerAt(0.5) + coarseBiasHz)) / 1.0;

  SECTION("Legacy continuation without coherent chirp flag preserves finite-difference acceleration") {
    auto [tracker, recovered] = runScenario(false, trueChirpHzS);
    CHECK_THAT(recovered->get_acceleration(0), Catch::Matchers::WithinAbs(expectedLegacyAcc, 1e-9));
    auto predicted = tracker.predict(recovered->get_current(0), recovered->get_acceleration(0), cpi);
    CHECK(std::abs(predicted.get_doppler().front() - expectedNextDoppler) > 0.5);

    auto coasted = tracker.process(&empty, 3000);
    REQUIRE(coasted->get_n() == 1);
    CHECK(std::abs(coasted->get_current(0).get_doppler().front() - expectedNextDoppler) > 0.5);
  }

  SECTION("Coherent chirp feedback locks exact chirp rate and predicts next CPI within 0.02 Hz") {
    auto [tracker, recovered] = runScenario(true, trueChirpHzS);
    CHECK_THAT(recovered->get_acceleration(0), Catch::Matchers::WithinAbs(trueChirpHzS, 1e-9));
    CHECK_THAT(recovered->get_current(0).get_doppler().front(),
      Catch::Matchers::WithinAbs(trueDopplerAt(1.5), 1e-9));

    auto predicted = tracker.predict(recovered->get_current(0), recovered->get_acceleration(0), cpi);
    CHECK(std::abs(predicted.get_doppler().front() - expectedNextDoppler) < 0.02);

    // Subsequent ordinary refresh at CPI 5 keeps fine-Doppler continuity into continuationSeeds().
    auto det5 = makeOrdinary(5, trueDelayAt(2.0), expectedNextDoppler);
    auto refreshed = tracker.process(&det5, 3000);
    REQUIRE(refreshed->get_n() == 1);
    const auto seeds = tracker.continuationSeeds();
    REQUIRE(seeds.size() == 1);
    CHECK_THAT(seeds.front().doppler, Catch::Matchers::WithinAbs(expectedNextDoppler, 1e-9));
    CHECK_THAT(seeds.front().acceleration, Catch::Matchers::WithinAbs(trueChirpHzS, 1e-9));
    const double predictedCpi6Doppler = seeds.front().doppler + seeds.front().acceleration * cpi;
    CHECK(std::abs(predictedCpi6Doppler - trueDopplerAt(2.5)) < 0.02);
  }

  SECTION("Coherent chirp feedback clamps extreme values and falls back on non-finite input") {
    auto [clampedPosTracker, clampedPos] = runScenario(true, 42.0);
    (void)clampedPosTracker;
    CHECK_THAT(clampedPos->get_acceleration(0), Catch::Matchers::WithinAbs(25.0, 1e-9));

    auto [clampedNegTracker, clampedNeg] = runScenario(true, -42.0);
    (void)clampedNegTracker;
    CHECK_THAT(clampedNeg->get_acceleration(0), Catch::Matchers::WithinAbs(-25.0, 1e-9));

    auto [nanTracker, nanRec] = runScenario(true, std::numeric_limits<double>::quiet_NaN());
    (void)nanTracker;
    CHECK_THAT(nanRec->get_acceleration(0), Catch::Matchers::WithinAbs(expectedLegacyAcc, 1e-9));
  }
}

TEST_CASE("Model-0 constant-frequency continuation never overwrites track acceleration with zero",
  "[tracker][causal-continuation][rate-provenance]")
{
  using Cohort = blah2::integration::CausalContinuationCohort;
  constexpr double cpi = 0.5;
  constexpr double rangeRes = 299792458.0 / 6144000.0;
  constexpr double lambda = 299792458.0 / 509000000.0;
  constexpr double d0 = 100.0;
  // Exact Astra #5 counterexample: previous acceleration +4 Hz/s, 0.5 s CPI,
  // Doppler moves 38 -> 40 -> 42 Hz, next prediction must be 44 Hz (NOT 42 Hz).
  const auto delayAt = [&](double tSec) {
    return d0 - lambda * (38.0 * tSec + 0.5 * 4.0 * tSec * tSec) / rangeRes;
  };
  const auto makeOrdinary = [&](uint64_t seq, double delay, double doppler) {
    Detection det(delay, doppler, 12.0);
    auto ev = sourceEvidence(7, seq, 1);
    ev.bank = 0;
    det.set_evidence({ev});
    return det;
  };

  auto setupTracker = [&]() {
    Tracker tracker(2, 17, 16, cpi, 10.0, rangeRes, lambda, 7.0, true);
    auto det1 = makeOrdinary(1, delayAt(0.0), 38.0);
    REQUIRE(tracker.process(&det1, 1000)->get_n() == 1);
    auto det2 = makeOrdinary(2, delayAt(0.5), 40.0);
    auto confirmed = tracker.process(&det2, 1500);
    REQUIRE(confirmed->get_n() == 1);
    REQUIRE(confirmed->get_state(0) == "ACTIVE");
    REQUIRE_THAT(confirmed->get_acceleration(0), Catch::Matchers::WithinAbs(4.0, 1e-9));
    return tracker;
  };

  Detection empty(std::vector<double>{}, std::vector<double>{}, std::vector<double>{});

  SECTION("Admitted model-0 constant-frequency token preserves +4 Hz/s and predicts 44 Hz") {
    auto tracker = setupTracker();
    auto recovered = tracker.process(&empty, 2000, [&](const std::string& id) {
      Detection meas(delayAt(1.0), 42.0, 14.0);
      auto ev = sourceEvidence(7, 3, 2);
      ev.bank = 5;
      meas.set_evidence({ev});
      auto cohort = std::make_shared<Cohort>();
      cohort->epoch = 7;
      cohort->frozenSequence = 1;
      cohort->plannedTrackIds = {id};
      cohort->spanSamples = cohort->hopSamples = 10;
      cohort->familyPfa = 0.01 / 4.0;
      cohort->reserve();
      // Model 0 constrained-zero: residualDopplerRate=0, hasCoherentDopplerRate=false, coherentDopplerRateHzS=0.
      Tracker::Continuation cont{meas, 1, 2000, 0, 0, 0, cohort, 0.0, 0.0, false, 0.0};
      return std::vector<Tracker::Continuation>{cont};
    });
    REQUIRE(recovered->get_n() == 1);
    REQUIRE(tracker.consumedContinuations().size() == 1);
    CHECK_THAT(recovered->get_acceleration(0), Catch::Matchers::WithinAbs(4.0, 1e-9));
    auto nextPred = tracker.predict(recovered->get_current(0), recovered->get_acceleration(0), cpi);
    CHECK_THAT(nextPred.get_doppler().front(), Catch::Matchers::WithinAbs(44.0, 1e-9));
  }

  SECTION("Genuine MeasuredFit token separates +0.25 Hz/s residual increment from +4.25 Hz/s absolute rate") {
    auto tracker = setupTracker();
    auto recovered = tracker.process(&empty, 2000, [&](const std::string& id) {
      Detection meas(delayAt(1.0), 42.0, 14.0);
      auto ev = sourceEvidence(7, 3, 2);
      ev.bank = 5;
      meas.set_evidence({ev});
      auto cohort = std::make_shared<Cohort>();
      cohort->epoch = 7;
      cohort->frozenSequence = 1;
      cohort->plannedTrackIds = {id};
      cohort->spanSamples = cohort->hopSamples = 10;
      cohort->familyPfa = 0.01 / 4.0;
      cohort->reserve();
      // Residual increment +0.25 Hz/s, absolute fitted rate +4.25 Hz/s.
      Tracker::Continuation cont{meas, 1, 2000, 0, 0, 1, cohort, 0.25, 0.0, true, 4.25};
      return std::vector<Tracker::Continuation>{cont};
    });
    REQUIRE(recovered->get_n() == 1);
    REQUIRE(tracker.consumedContinuations().size() == 1);
    CHECK_THAT(tracker.consumedContinuations().front().residualDopplerRate,
      Catch::Matchers::WithinAbs(0.25, 1e-9));
    CHECK_THAT(recovered->get_acceleration(0), Catch::Matchers::WithinAbs(4.25, 1e-9));
    auto nextPred = tracker.predict(recovered->get_current(0), recovered->get_acceleration(0), cpi);
    CHECK_THAT(nextPred.get_doppler().front(), Catch::Matchers::WithinAbs(44.125, 1e-9));
  }

  SECTION("Sparse interior-censored coherent continuation support is admitted while non-descending support is rejected") {
    Tracker tracker(1, 17, 16, 1.0, 0.0, 100.0, 2.0);
    auto seed = Detection(10.0, 0.0, 20.0);
    auto seedEv = sourceEvidence(9, 8, 1);
    seedEv.bank = 0;
    seed.set_evidence({seedEv});
    auto t0 = tracker.process(&seed, 8000);
    REQUIRE(t0->get_n() == 1);
    const std::string tid = t0->get_id(0);

    // Nominal depth-8 (bank=7) token frozen at 8, due at 16, with CPI 13 censored:
    // contributing sequences = {16, 15, 14, 12, 11, 10, 9} (depth=7, strictly descending, age 0 present).
    Detection::Evidence sparseEv{};
    sparseEv.epoch = 9;
    sparseEv.newestSequence = 16;
    sparseEv.depth = 7;
    sparseEv.bank = 7;
    sparseEv.sequences = {16, 15, 14, 12, 11, 10, 9, 0};

    auto cohort = std::make_shared<Cohort>();
    cohort->epoch = 9;
    cohort->frozenSequence = 8;
    cohort->plannedTrackIds = {tid};
    cohort->spanSamples = cohort->hopSamples = 10;
    cohort->familyPfa = 0.01 / 4.0;
    cohort->reserve();

    // First verify non-descending / fabricated duplicate sequences are rejected.
    auto badEv = sparseEv;
    badEv.sequences[3] = 14; // non-descending duplicate
    Detection badMeas(10.0, 0.0, 20.0);
    badMeas.set_evidence({badEv});
    Tracker::Continuation badCont{badMeas, 8, 16000, 0, 0, 0, cohort};
    auto rejected = tracker.process(&empty, 16000, [&](const std::string&) {
      return std::vector<Tracker::Continuation>{badCont};
    });
    CHECK(tracker.consumedContinuations().empty());
    CHECK(rejected->get_current_source(0) == Track::Source::prediction);

    // Now admit genuine sparse support with age-0 active at seq 16.
    Detection goodMeas(10.0, 0.0, 20.0);
    goodMeas.set_evidence({sparseEv});
    Tracker::Continuation goodCont{goodMeas, 8, 17000, 0, 0, 0, cohort};
    auto admitted = tracker.process(&empty, 17000, [&](const std::string&) {
      return std::vector<Tracker::Continuation>{goodCont};
    });
    REQUIRE(tracker.consumedContinuations().size() == 1);
    CHECK(tracker.consumedContinuations().front().evidence.depth == 7);
    CHECK(tracker.consumedContinuations().front().evidence.sequences[6] == 9);
    CHECK(tracker.frame_diagnostics().independentCredits == 1);
    CHECK(admitted->get_current_source(0) == Track::Source::detector);
  }
}

TEST_CASE("Bank-aware sparse evidence validator is shared across Detection, Tracker, and JSON serialization",
  "[tracker][lineage][recheck-4]")
{
  // Bank-7 sparse [18,17,15,14,13,12,11] (CPI 16 censored, depth=7, trailing slot zero).
  Detection::Evidence sparse{};
  sparse.epoch = 5;
  sparse.newestSequence = 18;
  sparse.depth = 7;
  sparse.bank = 7;
  sparse.sequences = {18, 17, 15, 14, 13, 12, 11, 0};

  REQUIRE(Detection::valid_evidence(sparse));

  // Verify to_json and to_json_km emit non-null JSON with exact 7 sparse support sequences.
  Detection det(42.0, 15.0, 14.5);
  det.set_evidence({sparse});
  det.set_evidence_identity(5, 18);

  const std::string jsonStr = det.to_json(18000);
  rapidjson::Document doc;
  doc.Parse(jsonStr.c_str());
  REQUIRE_FALSE(doc.HasParseError());
  REQUIRE(doc.HasMember("evidence"));
  REQUIRE(doc["evidence"].IsArray());
  REQUIRE(doc["evidence"].Size() == 1);
  REQUIRE(doc["evidence"][0].IsObject());
  CHECK(std::string(doc["evidence"][0]["kind"].GetString()) == "phase_coherent");
  CHECK(doc["evidence"][0]["cpis"].GetUint() == 7u);
  CHECK(doc["evidence"][0]["bank"].GetUint() == 7u);
  REQUIRE(doc["evidence"][0]["support_sequences_exact"].IsArray());
  REQUIRE(doc["evidence"][0]["support_sequences_exact"].Size() == 7);
  const std::array<const char*, 7> expectedSeqs{"18", "17", "15", "14", "13", "12", "11"};
  for (rapidjson::SizeType i = 0; i < 7; ++i)
    CHECK(std::string(doc["evidence"][0]["support_sequences_exact"][i].GetString()) == expectedSeqs[i]);

  const std::string kmStr = det.to_json_km(18000, 1000000u);
  rapidjson::Document kmDoc;
  kmDoc.Parse(kmStr.c_str());
  REQUIRE_FALSE(kmDoc.HasParseError());
  REQUIRE(kmDoc["evidence"][0].IsObject());
  CHECK(kmDoc["evidence"][0]["cpis"].GetUint() == 7u);

  // Verify to_calibration_evidence_json does NOT throw and preserves exact sparse lineage.
  std::string calStr;
  REQUIRE_NOTHROW(calStr = det.to_calibration_evidence_json(18000));
  rapidjson::Document calDoc;
  calDoc.Parse(calStr.c_str());
  REQUIRE_FALSE(calDoc.HasParseError());
  REQUIRE(calDoc["candidates"][0]["depth"].GetUint() == 7u);
  REQUIRE(calDoc["candidates"][0]["support_sequences_exact"].Size() == 7);
  for (rapidjson::SizeType i = 0; i < 7; ++i)
    CHECK(std::string(calDoc["candidates"][0]["support_sequences_exact"][i].GetString()) == expectedSeqs[i]);

  // Trailing non-zero element after depth must be rejected.
  auto badTrailing = sparse;
  badTrailing.sequences[7] = 10;
  CHECK_FALSE(Detection::valid_evidence(badTrailing));
  Detection badDet(42.0, 15.0, 14.5);
  badDet.set_evidence({badTrailing});
  CHECK_THROWS_AS(badDet.to_calibration_evidence_json(18000), std::invalid_argument);

  // Bank < 5 (ordinary / temporal power TBD) must STILL reject interior gaps and non-power-of-two depth.
  auto badPowerGap = sparse;
  badPowerGap.bank = 2;
  badPowerGap.depth = 4;
  badPowerGap.sequences = {18, 17, 15, 14, 0, 0, 0, 0};
  CHECK_FALSE(Detection::valid_evidence(badPowerGap));

  auto badPowerDepth = sparse;
  badPowerDepth.bank = 2;
  CHECK_FALSE(Detection::valid_evidence(badPowerDepth));

  // Coherent reinforcement remains strict (requires full nominal depth 8 for bank 7).
  auto primary = sourceEvidence(5, 18, 1);
  primary.bank = 0;
  CHECK_FALSE(Detection::reinforce_current(primary, sparse, 2.0, 1, 2, 0, 0));
}
