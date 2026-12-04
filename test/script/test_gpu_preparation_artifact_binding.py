import copy,importlib.util,json,re,tempfile,unittest
from pathlib import Path
ROOT=Path(__file__).resolve().parents[2]
s=importlib.util.spec_from_file_location('binding',ROOT/'script/gpu_artifact_binding.py');m=importlib.util.module_from_spec(s);s.loader.exec_module(m)
class BindingAbi(unittest.TestCase):
 def test_cpp_and_python_coherent_abi_are_exactly_seven(self):
  text=(ROOT/'src/process/integration/CoherentReduction.h').read_text();abi=int(re.search(r'backendAbi\s*=\s*(\d+)',text).group(1))
  self.assertEqual(abi,7);self.assertEqual(m.FACTORIES['portable']['blah2_gpu_create_coherent'],(abi,'--coherent-v1'))
 def events(self,root,abi):
  for n in ('blah2',*(v[0] for v in m.WORKERS.values()),*(v[0] for v in m.MODULES.values())):(root/n).write_bytes(n.encode())
  binding=m.prepare(root/'blah2',True);common={'schema':1,'nonce':binding['nonce'],'pid':222,'parent':111};factory='blah2_gpu_create_coherent';mode='--coherent-v1'
  events=[dict(common,event='worker-spawn',pid=111,parent=1,workerPid=222,workerRole='worker',executablePath=binding['artifacts']['worker']['path']),dict(common,event='worker-start',workerRole='worker',worker=binding['artifacts']['worker']),dict(common,event='module-attempt',role='portable'),dict(common,event='module-loaded',role='portable',module=binding['artifacts']['portable'],abi=abi,factory=factory,workerMode=mode,deviceRequest='test',driverStatus={'available':True,'devices':[{'id':'test','vendorId':1,'deviceId':2,'driverVersionRaw':3}]}),dict(common,event='backend-start',role='portable',factory=factory,workerMode=mode)]
  return binding,''.join(m.PREFIX+json.dumps(e)+'\n' for e in events)
 def test_exact_seven_receipt_is_admitted(self):
  with tempfile.TemporaryDirectory() as tmp:
   b,e=self.events(Path(tmp),7);self.assertTrue(m.validate(b,e,111)['passed'])
 def test_six_receipt_is_rejected_in_seven_closure(self):
  with tempfile.TemporaryDirectory() as tmp:
   b,e=self.events(Path(tmp),6)
   with self.assertRaisesRegex(ValueError,'ABI'):m.validate(b,e,111)
if __name__=='__main__':unittest.main()
