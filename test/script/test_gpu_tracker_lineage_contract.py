#!/usr/bin/env python3
"""Compile the production shader's pure lineage functions as bounded C++.

This verifies the actual integer contract, not Vulkan execution or RF PFA.
The separate --temporal-parity GPU fixture covers production stage wiring.
"""
import os
from pathlib import Path
import re
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[2]

DRIVER = r'''
#include <array>
#include <cstdint>
#include <iostream>
#include <set>
#include <stdexcept>
#include <vector>
#include "process/tracker/ConfirmationContract.h"
using tracker_confirmation::confirmationDepthValid;
using tracker_confirmation::confirmationDisjoint;
using uint=unsigned;
// PRODUCTION_FUNCTIONS
void check(bool value,const char* label){if(!value)throw std::runtime_error(label);}
struct Ring {
 std::vector<uint> words;uint head=0,length=0;
 explicit Ring(uint capacity):words(capacity){}
 uint recent()const{uint result=0;
  for(uint age=1;age<=length&&age<=7;++age)
   if(lineageVote(words[(head+length-age)%words.size()],true))result|=1u<<(age-1);
  return result;}
 void append(uint word){uint slot=(head+length)%words.size();
  if(length<words.size())++length;else head=(head+1)%words.size();words[slot]=word;}
 uint votes(uint n,bool experimental)const{uint result=0;
  for(uint j=length>n?length-n:0;j<length;++j)
   result+=lineageVote(words[(head+j)%words.size()],experimental);
  return result;}
};
int main()try{
 unsigned cases=0;
 check(lineageCounterNext(3,0,4,0)&&lineageCounterNext(UINT32_MAX,0,0,1),"adjacent identity rejected");
 check(!lineageCounterNext(3,0,3,0)&&!lineageCounterNext(3,0,5,0)&&
  !lineageCounterNext(UINT32_MAX,UINT32_MAX,0,0),"duplicate/gap/overflow identity accepted");
 check(lineageTemporalNext(8,9)&&!lineageTemporalNext(8,8)&&!lineageTemporalNext(8,10)&&
  !lineageTemporalNext(8,0)&&!lineageTemporalNext(0xfffffffeu,0xfffffffeu),"ring identity gap/reset accepted");
 for(bool experimental:{false,true})for(uint state=0;state<4;++state)
  for(uint source:{0u,4u,8u})for(uint depth:{0u,1u,2u,4u,8u})for(bool credit:{false,true}){
   const auto word=lineageWord(state,source,depth,credit,experimental);
   const bool valid=(source==0?depth==0:depth!=0)&&source!=8&&!(state==3&&source==4)&&!(experimental&&credit&&source==0)&&
    (experimental||(source!=8&&(source==0||depth==1)));
   check(lineageWordValid(word,experimental)==valid,"history validation differs");
   check(lineageDepth(word,experimental)==depth,"support depth roundtrip differs");
   if(!experimental)check(word==(state|source|(depth<<4)),"ordinary schema3 bytes changed");
   ++cases;
  }
 for(uint depth:{1u,2u,4u,8u})for(uint mask=0;mask<128;++mask){bool expected=true;
  for(uint age=1;age<depth;++age)if(mask&(1u<<(age-1)))expected=false;
  check(lineageDisjoint(depth,mask)==expected,"window boundary differs");++cases;}
 for(uint invalid:{0u,3u,5u,9u,32u,UINT32_MAX})
  check(!lineageDisjoint(invalid,0),"invalid support accepted");
 for(uint capacity:{100u,255u}){
  Ring ring(capacity);std::set<int> support;
  for(int frame=0;frame<900;++frame){uint depth=std::array<uint,3>{2,4,8}[frame%3];
   bool expected=true;for(int i=frame-int(depth)+1;i<=frame;++i)if(support.count(i))expected=false;
   const bool credit=lineageDisjoint(depth,ring.recent());
   check(credit==expected,"wrapped ring reused an actual CPI");
   if(credit)for(int i=frame-int(depth)+1;i<=frame;++i)support.insert(i);
   while(!support.empty()&&*support.begin()<frame-8)support.erase(support.begin());
   ring.append(lineageWord(1,4,depth,credit,true));++cases;
  }
 }
 Ring mixed(100);for(uint frame=0;frame<7;++frame){const uint source=4;
  bool credit=lineageDisjoint(2,mixed.recent());mixed.append(lineageWord(1,source,2,credit,true));
  check(mixed.votes(7,true)==frame/2+1,"overlapping detector windows double credited");
  if(frame==5)check(mixed.votes(6,true)<4,"disjoint 4-of-6 falsely became feasible");}
 check(mixed.votes(7,true)==4,"feasible 4-of-7 boundary failed");
 Ring impulse(100);impulse.append(lineageWord(0,4,2,true,true));
 for(unsigned frame=1;frame<8;++frame){const bool credit=lineageDisjoint(8,impulse.recent());
  impulse.append(lineageWord(1,4,8,credit,true));check(impulse.votes(8,true)==1,"one impulse manufactured persistence");}
 for(uint bits=0;bits<64;++bits){Ring ordinary(100);uint expected=0;
  for(uint i=0;i<6;++i){bool hit=(bits&(1u<<i))!=0;expected+=hit;
   ordinary.append(lineageWord(hit?1:0,hit?4:0,hit?1:0,hit,false));}
  check(ordinary.votes(6,false)==expected,"ordinary 4-of-6 semantics changed");++cases;}
 std::cout<<"PASS production lineage integer contract cases="<<cases
  <<" mixed_windows=1 impulse=1 boundaries=1 gap_reset_identity=1 wrap=1 ordinary_parity=1\n";
 return 0;
}catch(const std::exception& e){std::cerr<<e.what()<<'\n';return 1;}
'''


class TrackerLineageContract(unittest.TestCase):
    def test_temporal_reset_retains_tokens_until_canonical_disposition(self):
        detector = (ROOT / "src/process/detection/DetectorIntegration.h").read_text()
        reset = detector.split("  void reset(bool retainPendingDispositions = false)", 1)[1].split(
            "  void preflightCoherent", 1)[0]
        self.assertIn("evidence_.reset(); clock_.reset();", reset)
        self.assertIn("if (!retainPendingDispositions) causalCandidates_.clear();", reset)
        self.assertIn("coherent_->reset()", reset)
        pipeline = (ROOT / "src/process/pipeline/RadarPipeline.h").read_text()
        temporal = pipeline.split("  Products temporalProducts(", 1)[1].split("  Tracker makeTracker()", 1)[0]
        self.assertEqual(pipeline.count("integration->reset(/*retainPendingDispositions=*/true)"), 1)
        self.assertLess(temporal.index("integration->reset(/*retainPendingDispositions=*/true)"),
                        temporal.index("qualifyCoherent(metrics, coherentInput"))
        self.assertIn("if (integration) integration->reset();", pipeline)

    def test_causal_due_dispositions_cover_early_dispatch_and_qualification_refusals(self):
        source = (ROOT / "src/process/detection/DetectorIntegration.h").read_text()
        evaluate = source.split("  void evaluateContinuations(", 1)[1].split("\npublic:", 1)[0]
        qualify = source.split("  void qualifyCoherent(", 1)[1].split("  bool evaluateDyadic", 1)[0]
        self.assertLess(evaluate.index("std::vector<const CausalCandidate*> due"),
                        evaluate.index("if(plan.refusal)"))
        self.assertIn("result.causalDue+=due.size();", evaluate)
        self.assertIn("for(const auto* candidate:due)result.excludeDue(exclusion(*candidate,reason,false));", evaluate)
        self.assertIn("refuseDue(plan.refusal)", evaluate)
        self.assertIn('refuseDue("causal_work_capacity_exceeded")', evaluate)
        self.assertIn("refuseDue(chargeRefusal)", evaluate)
        self.assertIn("result.causalEvaluated += due.size();", evaluate)
        self.assertIn("if(!outcome.observed)result.excludeDue", evaluate)
        for reason in ("causal_token_cohort_or_geometry_invalid", "causal_projected_support_depth_mismatch",
                       "causal_projected_support_unavailable", "causal_projected_delay_excluded",
                       "causal_projected_doppler_excluded", "causal_training_unavailable",
                       "causal_training_nonpositive_or_nonfinite", "causal_cut_power_nonfinite",
                       "causal_audit_threshold_invalid", "causal_frozen_threshold_invalid",
                       "causal_evaluation_invalid_argument", "causal_evaluation_disposition_missing"):
            self.assertIn(reason, evaluate)
        self.assertNotIn(".refused = true", evaluate)
        self.assertNotIn("causalCandidates_.clear()", qualify)
        self.assertGreaterEqual(qualify.count("cancelContinuations(*result"), 3)
        cancel = source.split("  void cancelContinuations(", 1)[1].split("  void evaluateContinuations(", 1)[0]
        self.assertIn("token.epoch==epoch&&token.dueSequence==sequence", cancel)
        self.assertIn("result.excludeDue", cancel)
        self.assertIn("result.cancelToken", cancel)
        self.assertLess(cancel.index("result.cancelToken"), cancel.index("causalCandidates_.clear()"))
        self.assertIn("causalDue==causalObservations.size()+causalDueExclusions.size()", source)
        self.assertIn("causalEvaluated==causalObservations.size()+attempted", source)
        self.assertIn("causalCancellationCapacity = 32 * causalEndpointModels * (2+4+8)", source)
        for field in ("disposition_schema", "due_frozen_candidates", "tested_frozen_candidates",
                      "evaluated_frozen_candidates_semantics", "due_disposition_complete",
                      "due_exclusion_capacity", "due_exclusions_omitted", "cancelled_token_capacity",
                      "cancelled_frozen_candidates", "cancelled_tokens_omitted", "attempted"):
            self.assertIn(f'writer.Key("{field}")', source)
        self.assertIn('terminalTokens("due_exclusions"', source)
        self.assertIn('terminalTokens("cancelled_tokens"', source)

    def test_causal_due_charge_survives_qualification_and_empty_evaluation(self):
        source = (ROOT / "src/process/detection/DetectorIntegration.h").read_text()
        charge = source.split("  static const char* chargeDueContinuations(", 1)[1].split(
            "  void cancelContinuations(", 1)[0]
        cancel = source.split("  void cancelContinuations(", 1)[1].split("  void evaluateContinuations(", 1)[0]
        evaluate = source.split("  void evaluateContinuations(", 1)[1].split("\npublic:", 1)[0]
        self.assertIn("CausalCohort::admitEndpoint(", charge)
        self.assertIn("CausalCohort::endpointCharge(", charge)
        self.assertIn('return "causal_endpoint_family_budget_exceeded"', charge)
        self.assertIn("if(!due.empty()) {", charge)
        self.assertIn("result.causalEndpointPlannedPfa=charge;result.causalEndpointPlannedTrials=trials;", charge)
        self.assertNotIn("+=", charge)
        self.assertIn("candidate.frozen.epoch()==epoch&&candidate.frozen.dueSequence()==sequence", cancel)
        self.assertLess(cancel.index("chargeDueContinuations(result,due,epoch,sequence)"),
                        cancel.index("causalCandidates_.clear()"))
        self.assertLess(evaluate.index("chargeDueContinuations(result,due,epoch,sequence)"),
                        evaluate.index("if(plan.refusal)"))
        self.assertLess(evaluate.index('refuseDue("causal_work_capacity_exceeded")'),
                        evaluate.index("if(chargeRefusal)"))
        self.assertNotIn("CausalCohort::endpointCharge(", evaluate)

    def test_joint_endpoint_allocation_uses_complete_immutable_cohorts(self):
        driver = r'''
#include "process/integration/CausalContinuationCohort.h"
#include <iostream>
#include <stdexcept>
using C=blah2::integration::CausalContinuationCohort;
void check(bool value){if(!value)throw std::runtime_error("joint endpoint allocation differs");}
int main(){unsigned cases=0;
 check(C::ordinaryFraction+C::continuationFraction==1);
 for(unsigned n:{1u,2u,32u})for(unsigned hop:{5u,10u,20u})for(unsigned span:{5u,10u,20u}){
  std::array<C,3> owned;std::array<const C*,3> due{};
  for(unsigned d=0;d<3;++d){auto& c=owned[d];c.epoch=7;c.spanSamples=span;c.hopSamples=hop;
   c.frozenSequence=100-(span/hop+bool(span%hop))-C::depths[d]+1;c.familyPfa=.01*C::continuationFraction;
   for(unsigned id=0;id<(d==1?1:n);++id)c.plannedTrackIds.push_back(std::to_string(id));
   c.reserve();check(c.valid());check(c.dueSequences[d]==100);due[d]=&c;}
  for(unsigned reset=0;reset<2;++reset){std::array<const C*,3> admitted{};std::array<uint64_t,3> masks{};
   for(unsigned d=0;d<3;++d)for(const auto& id:owned[d].plannedTrackIds)for(unsigned model=0;model<2;++model){
    check(!C::admitEndpoint(admitted,masks,&owned[d],C::depths[d],id,model));
    check(C::admitEndpoint(admitted,masks,&owned[d],C::depths[d],id,model));++cases;}
   auto duplicate=owned[0];check(C::admitEndpoint(admitted,masks,&duplicate,2,"0",0));
   check(C::admitEndpoint(admitted,masks,&owned[0],2,"missing",0));
   check(C::admitEndpoint(admitted,masks,&owned[0],3,"0",0));
   check(C::admitEndpoint(admitted,masks,&owned[0],2,"0",2));
  }
  for(unsigned mask=0;mask<8;++mask){auto selected=due;unsigned depths=0;uint64_t expected=0;
   for(unsigned d=0;d<3;++d)if(mask&(1u<<d)){++depths;expected+=2*owned[d].plannedTrackIds.size();}
    else selected[d]=nullptr;
   double charge=0;uint64_t trials=0;
   check(C::endpointCharge(selected,7,100,.0025,charge,trials));
   check(trials==expected);check(charge==.0025*(double(depths)/3));check(charge<=.0025);++cases;
  }
  for(unsigned fault=0;fault<8;++fault){auto invalid=owned;auto selected=due;
   for(unsigned d=0;d<3;++d)selected[d]=&invalid[d];
   if(fault==0)++invalid[0].epoch;
   if(fault==1)++invalid[0].dueSequences[0];
   if(fault==2)invalid[0].testPfa*=2;
   if(fault==3){invalid[0].familyPfa*=2;invalid[0].reserve();}
   if(fault==4)selected[1]=selected[0];
   if(fault==5){invalid[0].plannedTrackIds.clear();invalid[0].reserve();}
   if(fault==6){invalid[0].spanSamples=invalid[0].hopSamples=0;invalid[0].reserve();}
   if(fault==7){invalid[0].plannedTrackIds.push_back("0");invalid[0].reserve();}
   double charge=0;uint64_t trials=0;check(!C::endpointCharge(selected,7,100,.0025,charge,trials));++cases;
  }
 }
 std::cout<<"PASS canonical joint allocation cases="<<cases<<" mixed_membership=1 omissions_no_refund=1 malformed_refused=1\n";
}
'''
        with tempfile.TemporaryDirectory(prefix="tracker-joint-allocation-") as temporary:
            source, binary = Path(temporary) / "allocation.cpp", Path(temporary) / "allocation"
            source.write_text(driver)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra",
                            "-Werror", "-I", str(ROOT / "src"), str(source), "-o", str(binary)],
                           check=True, timeout=30)
            completed = subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=10)
            print(completed.stdout, end="")

    def test_contiguous_raw_support_clock_and_backend_admission(self):
        # Compile the exact production clock. Sequence disjointness is a valid
        # raw-support contract only behind this contiguous-CPI admission gate.
        source = (ROOT / "src/process/detection/DetectorIntegration.h").read_text()
        clock = re.search(r"class DetectorEvidenceClock \{.*?\n\};", source, re.S)
        self.assertIsNotNone(clock)
        driver = r'''
#include <array>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <iostream>
struct Detection {struct Evidence {uint64_t epoch=0,newestSequence=0;uint8_t depth=0;
 std::array<uint64_t,8> sequences{};};};
// CLOCK
void check(bool condition){if(!condition)throw std::runtime_error("raw support clock admission differs");}
int main(){unsigned cases=0;
 for(uint64_t span:{1u,100u,1000u})for(uint64_t hop:{1u,50u,100u,1000u,1001u}){
  DetectorEvidenceClock clock;bool changed=false;uint64_t epoch=0;
  for(uint64_t frame=0;frame<20;++frame){
   check(clock.observe(7,frame*hop,frame*hop+span,true,changed));
   check(changed==(frame!=0&&hop!=span));
   check(clock.current().newestSequence==(hop==span?frame+1:1));
   check(std::string(clock.resetReason())==(frame==0||hop==span?"none":
    hop<span?"raw_cpi_overlap":"raw_cpi_gap"));
   if(frame)check(clock.current().epoch==epoch+uint64_t(changed));
   epoch=clock.current().epoch;++cases;
  }
 }
 DetectorEvidenceClock clock;bool changed=false;
 check(clock.observe(1,0,100,true,changed));
 check(clock.observe(1,0,100,true,changed,true)&&!changed&&clock.current().newestSequence==1);
 check(clock.observe(2,100,200,true,changed)&&changed&&std::string(clock.resetReason())=="capture_epoch_changed");
 check(!clock.observe(2,200,200,true,changed)&&changed&&std::string(clock.resetReason())=="raw_interval_invalid");
 check(!clock.observe(2,200,300,false,changed)&&changed&&std::string(clock.resetReason())=="raw_position_unavailable");
 check(clock.current().depth==0);clock.reset();check(clock.current().newestSequence==0);
 std::cout<<"PASS exact raw clock cases="<<cases<<" overlap_gap_reset=1 duplicate=1 epoch=1 unavailable=1\n";
}
'''.replace("// CLOCK", clock[0])
        with tempfile.TemporaryDirectory(prefix="tracker-raw-admission-") as temporary:
            source_file, binary = Path(temporary) / "clock.cpp", Path(temporary) / "clock"
            source_file.write_text(driver)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra",
                            "-Werror", str(source_file), "-o", str(binary)], check=True, timeout=30)
            completed = subprocess.run([str(binary)], check=True, capture_output=True, text=True, timeout=10)
            print(completed.stdout, end="")

        pipeline = (ROOT / "src/process/pipeline/RadarPipeline.h").read_text()
        temporal = pipeline[pipeline.index("Products temporalProducts("):pipeline.index("temporal_->process(")]
        self.assertIn("temporalClock_.observe(position.epoch, position.first, position.end,", temporal)
        self.assertIn("if (metrics.historyReset)", temporal)
        self.assertIn("temporal_->reset(); temporalAvailable_ = 0;", temporal)
        self.assertIn("resetTracker();", temporal)
        canonical = (ROOT / "src/process/pipeline/CanonicalRadar.cpp").read_text()
        self.assertIn("if (input.firstInputSample != expected)", canonical)
        self.assertIn('clear("input_discontinuity", true);', canonical)
        self.assertIn("residentFrontend->resetInput();", canonical)
        self.assertEqual(canonical.count("pendingFirstInputSample += uint64_t(samples) * decimation;"), 4)
        self.assertIn("Resident temporal input sample lineage unavailable", canonical)

    def test_restore_alias_guard_owns_only_tracker_buffers(self):
        source = (ROOT / "core/GpuTracker.private.h").read_text()
        restore = re.search(r"void restore\(const TrackerConfig& envelope.*?\n }", source, re.S)
        self.assertIsNotNone(restore)
        guard = re.search(r"for\(const Buffer\* buffer:\{([^}]*)\}\)if\(buffer&&buffer->mapped\)",
                          restore.group(0))
        self.assertIsNotNone(guard)
        self.assertEqual(guard.group(1),
                         "banks_[0].get(),banks_[1].get(),metadata_.get(),clutterPersistence_.get(),&post_,&scratch_,canonicalProducts_,canonicalState_.get()")

    def test_native_cli_confirmation_admission(self):
        # Compile the exact native CLI admission stanza, without SDK/device or
        # full executable startup. The production helper remains the owner.
        source = (ROOT / "src/blah2.cpp").read_text()
        statement = re.search(r"if\(isTracker\)\s+tracker_confirmation::validate\(m,n,nDelete,\s*"
                              r"trackBeforeDetect \? trackBeforeDetectCpis : integrationCpis\);", source)
        self.assertIsNotNone(statement, "native CLI must validate before backend projection")
        driver = '''#include "process/tracker/ConfirmationContract.h"
#include <iostream>
int main(int argc,char** argv)try{
 if(argc!=7)return 2;
 unsigned m=std::stoul(argv[1]),n=std::stoul(argv[2]),nDelete=std::stoul(argv[3]);
 bool isTracker=std::stoul(argv[4]),trackBeforeDetect=std::stoul(argv[5]);
 unsigned trackBeforeDetectCpis=std::stoul(argv[6]),integrationCpis=trackBeforeDetect?1:trackBeforeDetectCpis;
 // CLI_ADMISSION
 return 0;
}catch(const std::exception& error){std::cerr<<error.what();return 1;}
'''.replace("// CLI_ADMISSION", statement[0])
        with tempfile.TemporaryDirectory(prefix="tracker-cli-admission-") as temporary:
            source_file, binary = Path(temporary) / "admission.cpp", Path(temporary) / "admission"
            source_file.write_text(driver)
            subprocess.run([os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra",
                            "-Werror", "-I", str(ROOT / "src"), str(source_file), "-o", str(binary)],
                           check=True, timeout=30)
            for depth in (1, 2, 4, 8):
                minimum = 1 + depth * 3
                for window, misses, enabled, accepted in (
                    (minimum, depth - 1, 1, True), (minimum - 1, depth - 1, 1, False),
                    (6, 3, 0, True), (6, 3, 1, depth == 1)):
                    result = subprocess.run([str(binary), "4", str(window), str(misses), str(enabled),
                                             str(int(depth > 2)), str(depth)], capture_output=True, text=True, timeout=5)
                    self.assertEqual(result.returncode == 0, accepted, result.stderr)
                    if not accepted:
                        self.assertIn(f"({minimum})", result.stderr)
                        self.assertIn("explicit replay qualification", result.stderr)
                if depth > 1:
                    result = subprocess.run([str(binary), "4", str(minimum), str(depth - 2), "1",
                                             str(int(depth > 2)), str(depth)], capture_output=True, text=True, timeout=5)
                    self.assertEqual(result.returncode, 1)
            print("PASS native CLI admission stencil depths=1,2,4,8 infeasible=1 coast=1 disabled=1")

    def test_production_integer_contract(self):
        source = (ROOT / "core/GpuTracker.private.h").read_text()
        match = re.search(r"// BEGIN PURE LINEAGE CONTRACT[^\n]*\n(.*?)"
                          r"// END PURE LINEAGE CONTRACT", source, re.S)
        self.assertIsNotNone(match)
        with tempfile.TemporaryDirectory(prefix="tracker-lineage-") as temporary:
            directory = Path(temporary)
            source_file = directory / "contract.cpp"
            source_file.write_text(DRIVER.replace("// PRODUCTION_FUNCTIONS", match[1]))
            binary = directory / "contract"
            command = [os.environ.get("CXX", "c++"), "-std=c++17", "-Wall", "-Wextra",
                       "-Werror", "-O1", "-I", str(ROOT / "src"), str(source_file), "-o", str(binary)]
            if os.environ.get("LINEAGE_SANITIZE") == "1":
                command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer"]
            subprocess.run(command, check=True, timeout=30)
            completed = subprocess.run([str(binary)], check=True, text=True,
                                       capture_output=True, timeout=10)
            self.assertIn("ordinary_parity=1", completed.stdout)
            print(completed.stdout, end="")


if __name__ == "__main__":
    unittest.main()
