require 'set'
require 'socket'

# The ports the tests listen on, or connect to with nothing listening. A port is drawn by binding port 0 on every local
# address, as an acceptor binds its port, reading the port the system chose and closing the probe again, so it is free
# when it is drawn but not held: two draws can return the same port. free_port therefore remembers every port it has
# handed out in this process and draws again on a repeat, so no two draws in a process collide, whichever tests make
# them (#309, as TestPorts.h does for ut). It cannot know what another process drew: where a test and its child process
# would both draw, one of them draws every port.
module TestPorts
	HANDED_OUT = Set.new
	MUTEX = Thread::Mutex.new

	module_function

	# A port free on every local address that no earlier call in this process has returned.
	def free_port
		MUTEX.synchronize { free_port_from(HANDED_OUT) { probe_port } }
	end

	# count free ports, all different.
	def free_ports(count)
		Array.new(count) { free_port }
	end

	# The first port the block returns that handed_out does not hold yet, which it then holds too.
	def free_port_from(handed_out)
		1000.times do
			port = yield
			return port if handed_out.add?(port)
		end
		raise 'free_port_from: 1000 probes returned only ports already handed out'
	end

	# The port the system hands a bind(0) probe on every local address, which is closed again.
	def probe_port
		probe = Socket.new(:INET, :STREAM)
		probe.bind(Addrinfo.tcp('0.0.0.0', 0))
		probe.local_address.ip_port
	ensure
		probe&.close
	end
end
