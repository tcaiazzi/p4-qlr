start: image clean
	docker run -v "$$(pwd)":/ns3/assets -v "$$(pwd)/ns-3.46.1":/ns3/ns-3.46.1 -d -ti --name ns3bmv2 ns3bmv2
	docker exec ns3bmv2 /bin/bash -c 'pip install -r /ns3/ns-3.46.1/examples/qlrouting/requirements.txt --break-system-packages'

image:
	docker image inspect ns3bmv2 >/dev/null 2>&1 && echo "Image built." || docker build -t ns3bmv2 $$(pwd)/

clean:
	docker rm -f ns3bmv2 || true