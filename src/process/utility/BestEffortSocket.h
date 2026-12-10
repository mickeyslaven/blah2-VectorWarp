#pragma once
#include <algorithm>
#include <asio.hpp>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

namespace blah2 {
// Diagnostics only: no thread, waits, DNS, unbounded queue or exception escape.
// One <=64 KiB newline frame, at most sixteen ready completions per poll. A stalled
// partial frame closes its connection before retry, so it cannot splice JSON.
// In explicit reliable replay mode, initial connect and bounded flush ensure no
// timing/cycleEvidence frames are dropped on loopback before shutdown.
class BestEffortSocket {
 using Clock=std::chrono::steady_clock;
 asio::io_context io_;asio::ip::tcp::endpoint endpoint_;asio::ip::tcp::socket socket_{io_};
 std::shared_ptr<std::string> pending_;size_t offset_=0;
 bool reliable_=false,connecting_=false,writing_=false,connected_=false;
 Clock::time_point deadline_{},retry_{};uint64_t dropped_=0,generation_=0;
 void failed(){asio::error_code ignored;socket_.close(ignored);connected_=false;
  ++generation_;connecting_=writing_=false;if(pending_){++dropped_;pending_.reset();}
  retry_=Clock::now()+std::chrono::seconds(5);}
 void startConnect(){if(connected_||connecting_)return;connecting_=true;
  deadline_=Clock::now()+std::chrono::seconds(2);const auto generation=generation_;
  socket_.async_connect(endpoint_,[this,generation](asio::error_code ec){
   if(generation!=generation_)return;
   connecting_=false;
   if(ec){failed();return;}
   connected_=true;});}
 void write(){writing_=true;auto buffer=pending_;const auto generation=generation_;
  socket_.async_write_some(asio::buffer(buffer->data()+offset_,buffer->size()-offset_),
  [this,buffer,generation](asio::error_code ec,size_t n){
   if(generation!=generation_)return;
   writing_=false;
   if(ec||!n){failed();return;}
   offset_+=n;if(offset_==pending_->size()){pending_.reset();offset_=0;}
   else write();});}
 void pump(){io_.restart();for(unsigned i=0;i<16&&io_.poll_one();++i){}
  if((connecting_||pending_)&&Clock::now()>deadline_)failed();}
public:
 BestEffortSocket(const std::string& ip,uint16_t port,bool reliable=false)
  :endpoint_(asio::ip::make_address(ip),port),reliable_(reliable){
  if(reliable_){try{startConnect();pump();}catch(...){failed();}}}
 uint64_t dropped()const noexcept{return dropped_;}
 /// Drain any active non-blocking connect or queued frame up to timeout.
 bool flush(std::chrono::milliseconds timeout=std::chrono::milliseconds(500))noexcept{try{
  const auto stopAt=Clock::now()+timeout;
  while(connecting_||pending_){
   pump();if(!connecting_&&!pending_)return true;
   const auto now=Clock::now();if(now>=stopAt){failed();return false;}
   io_.restart();
   const auto slice=std::min(stopAt-now,
    std::chrono::duration_cast<Clock::duration>(std::chrono::milliseconds(5)));
   io_.run_one_for(slice);
  }
  return true;
 }catch(...){failed();return false;}}
 bool sendData(const std::string& data)noexcept{try{
  pump();if(data.size()>=65535){++dropped_;return false;}
  if(reliable_){
   if(!connected_&&!connecting_&&Clock::now()>=retry_)startConnect();
   if(connecting_||pending_)(void)flush(std::chrono::milliseconds(500));
  }
  if(pending_){++dropped_;return false;}
  if(!connected_){if(connecting_||Clock::now()<retry_){++dropped_;return false;}
   // Do not queue a frame while connecting: old event frames must not build up.
   startConnect();++dropped_;return false;}
  pending_=std::make_shared<std::string>(data);*pending_+='\n';offset_=0;
  deadline_=Clock::now()+std::chrono::seconds(2);write();pump();
  if(reliable_&&pending_)(void)flush(std::chrono::milliseconds(500));
  return true;
 }catch(...){failed();return false;}}
};
}
