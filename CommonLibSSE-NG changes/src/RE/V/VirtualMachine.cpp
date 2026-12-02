#include "RE/V/VirtualMachine.h"

#include "RE/S/SkyrimVM.h"

namespace RE
{
	namespace BSScript
	{
		namespace Internal
		{
			namespace
			{
				// CHANGE (see CHANGES.txt): the VM SKSE gave the plugin's Papyrus registration
				std::atomic<VirtualMachine*> g_fromSKSE{ nullptr };
			}

			void VirtualMachine::SetSingletonFromSKSE(IVirtualMachine* a_vm) noexcept
			{
				g_fromSKSE.store(static_cast<VirtualMachine*>(a_vm), std::memory_order_release);
			}

			VirtualMachine* VirtualMachine::GetSingletonStockRead() noexcept
			{
				auto vm = SkyrimVM::GetSingleton();
				return vm ? static_cast<VirtualMachine*>(vm->impl.get()) : nullptr;
			}

			VirtualMachine* VirtualMachine::GetSingleton()
			{
				// CHANGE: SKSE's VM first; the stock SkyrimVM read only on builds whose layout this
				// library knows (before 1.7: SkyrimVM::impl at 0x200 - 1.7.x moved it to 0x210)
				if (auto* vm = g_fromSKSE.load(std::memory_order_acquire)) {
					return vm;
				}
				if (REL::Module::get().version()[1] >= 7) {
					return nullptr;
				}
				return GetSingletonStockRead();
			}
		}
	}
}
