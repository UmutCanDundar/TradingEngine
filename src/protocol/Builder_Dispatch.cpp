#include "Builder_Dispatch.h"
#include "Parser_FIX.h"
#include "Builder_FIX.h"
#include "SessionManager.h"
#include "LoginController.h"
#include "OrderManager.h"
#include "Logger.h"

#include <atomic>
#include <cstddef>
#include <functional>

using common_function::to_underlying;

Builder_Dispatch::Builder_Dispatch(spscTxPacketQueue_t &builder_to_sender, spscOrderQueue_t &risk_to_builder, spscFIXRxSessionQueue_t &parser_to_fixbuilder_rx, spscFIXTxSessionQueue_t &parser_to_fixbuilder_tx,
                                   SessionManager &sess_mngr, SoupBinTcp &sbt, LoginController &login, TxPacketPoolManager &txPkt_pool, Builder_FIX &fixBuilder, OrderManager &ord_mngr) noexcept
                                   : builder_to_sender_(builder_to_sender), risk_to_builder_(risk_to_builder), parser_to_fixbuilder_rx_(parser_to_fixbuilder_rx), 
                                   parser_to_fixbuilder_tx_(parser_to_fixbuilder_tx), sess_mngr_(sess_mngr), sbt_(sbt), login_(login), txPkt_pool_(txPkt_pool), fixBuilder_(fixBuilder), ord_mngr_(ord_mngr)
{}

std::array<std::array<Builder_Dispatch::BuilderFunc, VENUE_COUNT>, PROTOCOL_COUNT> Builder_Dispatch::makeBuilderLookUpTable() noexcept
{
   std::array<std::array<Builder_Dispatch::BuilderFunc, VENUE_COUNT>, PROTOCOL_COUNT> Builder_table{};  // 3/6 being used

   Builder_table[to_underlying(Protocol::FIX)][to_underlying(Venue::BIST)] = &Builder_Dispatch::buildFIX;
   Builder_table[to_underlying(Protocol::OUCH)][to_underlying(Venue::BIST)] = &Builder_Dispatch::buildOUCH_BIST;
   Builder_table[to_underlying(Protocol::OUCH)][to_underlying(Venue::NASDAQ)] = &Builder_Dispatch::buildOUCH_NASDAQ;

   return Builder_table;
}

std::array<std::array<Builder_Dispatch::BuilderFunc, VENUE_COUNT>, PROTOCOL_COUNT> Builder_Dispatch::builder_table_ = makeBuilderLookUpTable();

bool Builder_Dispatch::dispatch()
{
   Order* order{nullptr};

   bool has_order = risk_to_builder_.pop(order);
   bool handled = false;

   FIXSessionMessage *fixSesMsg{nullptr};
   uint8_t session_index = sess_mngr_.getSessionIndex(Venue::BIST, Protocol::FIX);

   while (parser_to_fixbuilder_rx_.pop(fixSesMsg))
   {
      handled = true;
      buildFIX_ses_out(*fixSesMsg, session_index);
   }
      
   while (parser_to_fixbuilder_tx_.pop(fixSesMsg))
   {
      handled = true;
      buildFIX_ses_in(*fixSesMsg, session_index);
   }

   if(!has_order) return handled;

   std::invoke(builder_table_[to_underlying(order->protocol)][to_underlying(order->venue)], this, order);

   if(order->order_id == 0) 
      ord_mngr_.add_awaitingAck_order(*order);
   
   return true;
}

void Builder_Dispatch::buildFIX(Order *order) noexcept
{
   uint8_t session_index = sess_mngr_.getSessionIndex(Venue::BIST, Protocol::FIX);
 
   buildFIX_app(order, session_index);
   order->canModify.fetch_or(BUILDER_DONE, std::memory_order_release);
}

void Builder_Dispatch::buildOUCH_BIST(Order *order) noexcept 
{
   uint8_t session_index = sess_mngr_.getSessionIndex(Venue::BIST, Protocol::OUCH); 
   auto* buffer = ouchBuilder_bist_.build(*order);
   TxPacket *txPkt = txPkt_pool_.get_txPkt();
   txPkt->fillPacket(buffer->msg, buffer->len, session_index);
   builder_to_sender_.push(txPkt);
   order->canModify.fetch_or(BUILDER_DONE, std::memory_order_release);
}

void Builder_Dispatch::buildOUCH_NASDAQ(Order *order) noexcept
{
   uint8_t session_index = sess_mngr_.getSessionIndex(Venue::NASDAQ, Protocol::OUCH);
   auto *buffer = ouchBuilder_nasdaq_.build(*order);
   TxPacket *txPkt = txPkt_pool_.get_txPkt();
   txPkt->fillPacket(buffer->msg, buffer->len, session_index);
   builder_to_sender_.push(txPkt);
   order->canModify.fetch_or(BUILDER_DONE, std::memory_order_release);
}

void Builder_Dispatch::buildFIX_ses_in(FIXSessionMessage &fixSesMsg, uint8_t session_index) noexcept
{
   Buffer_FIX *buffer;

   switch (static_cast<FIXTypes>(fixSesMsg.msg_type))
   {
   case FIXTypes::ResendRequest:
      buffer = fixBuilder_.build<FIXTypes::ResendRequest>(session_index, fixSesMsg.begin_seqnum, fixSesMsg.end_seqnum);
      break;

   case FIXTypes::Logout:
      buffer = fixBuilder_.build<FIXTypes::Logout>(session_index);
      break;

   case FIXTypes::Logon:
   {
      if (!sess_mngr_.isSessionLoggedInBefore(session_index))
         buffer = fixBuilder_.build<FIXTypes::Logon>(session_index, true);
      else
         buffer = fixBuilder_.build<FIXTypes::Logon>(session_index, false);

      TxPacket *txPkt = txPkt_pool_.get_txPkt();
      txPkt->fillPacket(buffer->data, buffer->len, session_index, true);
      builder_to_sender_.push(txPkt);
      return;
   }
   default:
      return;
   }

   TxPacket *txPkt = txPkt_pool_.get_txPkt();
   txPkt->fillPacket(buffer->data, buffer->len, session_index);
   builder_to_sender_.push(txPkt);
}

void Builder_Dispatch::buildFIX_ses_out(FIXSessionMessage &fixSesMsg, uint8_t session_index) 
{
   Buffer_FIX *buffer;

   switch (static_cast<FIXTypes>(fixSesMsg.msg_type))
   {
   case FIXTypes::TestRequest:
      buffer = fixBuilder_.build<FIXTypes::Heartbeat>(session_index);
      break;

   case FIXTypes::ResendRequest:
   {
      auto& seq_fix = sess_mngr_.getSessionState(session_index)->fix;
      auto begin = fixSesMsg.begin_seqnum;
      auto end = fixSesMsg.end_seqnum;

      const uint32_t next_seqnum = seq_fix.get_next_seq();
      const uint32_t max_end = next_seqnum > 1 ? next_seqnum - 1 : 0;

      if (begin == 0)
         begin = 1;
      if (end == 0 || end > max_end)
         end = max_end;
      if (begin > end)
         return;

      for (uint32_t i = begin; i <= end; ++i)
      {
         auto *buffer = fixBuilder_.build_resend(seq_fix.get_buffer(i), session_index);
         TxPacket *txPkt = txPkt_pool_.get_txPkt();
         txPkt->fillPacket(buffer->data, buffer->len, session_index);
         builder_to_sender_.push(txPkt);
      }

      return;
   }
   case FIXTypes::Reject:
      buffer = fixBuilder_.build<FIXTypes::Logout>(session_index);
      break;

   case FIXTypes::Logout:
   {
      auto *state = sess_mngr_.getSessionState(session_index);
      LoginDecision login_decision;
      login_decision = login_.LoginDecider(state);
      if (login_decision == LoginDecision::TryAgain)
      {
         if (!sess_mngr_.isSessionLoggedInBefore(session_index))
            buffer = fixBuilder_.build<FIXTypes::Logon>(session_index, true);
         else
            buffer = fixBuilder_.build<FIXTypes::Logon>(session_index, false);

         state->last_login_attempt_ns = LoginController::NowNs();
         ++state->login_retry_count;

         TxPacket *txPkt = txPkt_pool_.get_txPkt();
         txPkt->fillPacket(buffer->data, buffer->len, session_index, true);
         builder_to_sender_.push(txPkt);
         return;
      }
      else
      {
         LOG_ERROR("Login failed after {} attempts for session {}",
                   ALLOWED_LOGIN_ATTEMPT, session_index);
         return;
      }

      break;
   }
   default:
      return;
   }

   TxPacket *txPkt = txPkt_pool_.get_txPkt();
   txPkt->fillPacket(buffer->data, buffer->len, session_index);
   builder_to_sender_.push(txPkt);
}

void Builder_Dispatch::buildFIX_app(Order *order, uint8_t session_index) noexcept
{
   Buffer_FIX *buffer;

   switch (static_cast<FIXTypes>(order->message_type))
   {
   case FIXTypes::NewOrderSingle:
      buffer = fixBuilder_.build<FIXTypes::NewOrderSingle>(session_index, *order);
      break;

   case FIXTypes::OrderCancelRequest:
      buffer = fixBuilder_.build<FIXTypes::OrderCancelRequest>(session_index, *order);
      break;

   case FIXTypes::OrderCancelReplaceRequest:
      buffer = fixBuilder_.build<FIXTypes::OrderCancelReplaceRequest>(session_index, *order);
      break;
   default:
      return;
   }

   TxPacket *txPkt = txPkt_pool_.get_txPkt();
   txPkt->fillPacket(buffer->data, buffer->len, session_index);
   builder_to_sender_.push(txPkt);
}



